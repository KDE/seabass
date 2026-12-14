// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include "gui/edit/save_context.hpp"
#include "infrastructure/scratch_database_vfs.hpp"
#include "infrastructure/scratch_dir_guard.hpp"

namespace seabass::gui
{

// The per-format, per-save write target: backs the catalog's database
// file up once, and -- when many items are about to hit one shared
// database on a slow stick (see infrastructure::shouldUseWholeFileReplace)
// -- redirects the writes to a local scratch copy that is committed back
// onto the stick in one durable atomic replace when the save finishes.
//
// Extracted from the three near-identical blocks the sync, clean-up and
// repair tasks used to carry. Obtained through SaveContext::shared() so
// every change of one save that writes the same catalog uses the same
// copy.
//
// Commit rule on finish: the scratch copy is committed when the save
// succeeded, or when it was cancelled/failed after at least one item was
// applied to it (those items are complete; the summary counts them).
// With zero items applied the scratch is simply discarded.
class FormatWriteSession
{
public:
    // format: "rekordbox" | "engine" | "onelibrary". catalogPath: the
    // PIONEER or Engine Library folder. itemCountHint: how many writes
    // this save is expected to make against the database (drives the
    // scratch decision). label: backup/log label, e.g. "sync".
    // anyItemCount: the save is playlist edits only for this format (see
    // SaveContext::playlistEditsOnly()), so the scratch copy is not held
    // back by the minimum item count, only by its cost.
    //
    // OneLibrary gets a scratch copy only that way. OneLibrary and Engine
    // get one only while the live database is one file (isOneFile()): the
    // copy is of the .db alone. Its commit runs after every other finish hook, so
    // after the writer's own fold (OneLibraryCueWriter::finishWriting()),
    // and refuses a copy that is not one file either.
    //
    // closesPerItem: how many files one item closes on the stick when it is
    // written directly (infrastructure::BulkWriteStrategyInputs). What a
    // close costs is asked of the stick's mount: on a FAT stick mounted
    // with "flush" it is most of what a direct write costs. Zero, the
    // default, counts no close cost: only a caller that measured its
    // closes passes a number (the track import, for Engine), so the
    // other saves decide as they always did.
    FormatWriteSession(std::string format, std::string catalogPath, int itemCountHint, std::string label,
                       SaveContext &ctx, bool anyItemCount = false, int closesPerItem = 0);

    const std::string &format() const { return m_format; }
    // Where writers should be pointed: the scratch copy's root (same
    // layout as the catalog folder) or the real catalog path.
    const std::string &writeRoot() const { return m_writeRoot; }
    const std::string &realRoot() const { return m_catalogPath; }
    const std::string &databaseFile() const { return m_dbFile; }
    bool usesScratch() const { return m_scratch.has_value(); }
    int itemsApplied() const { return m_itemsApplied; }

    // Call after each item that wrote through writeRoot().
    void noteItemApplied();

    // A playlist edit written straight into the stick's database: what
    // SaveContext measures as the per-edit cost (noteEngineEditStarted()).
    bool writesPlaylistEditsDirectly() const { return m_anyItemCount && !m_scratch; }

    // OneLibrary: the save's one writer for this database lives under
    // `key` (sharedOneLibraryWriter()), and at the commit it has to be on
    // this copy. A writer on the stick's own file wrote rows the copy
    // would bury, so commit() refuses then and the save goes back whole.
    void requireOneLibraryWriterUnder(std::string key) { m_writerKey = std::move(key); }
    // Every writer made under that key in this save, with the file it
    // opened: one made on any file but this copy is refused the same way
    // at the commit, even when it is gone by then.
    void noteOneLibraryWriterMadeOn(const std::string &dbFile);

    // The database file a format keeps everything in, for any caller.
    static std::string databaseFileFor(const std::string &format, const std::string &catalogPath);

    // Bytes in the database's -wal: 0 when there is none, nullopt when it
    // cannot be told.
    static std::optional<std::uintmax_t> walBytesOf(const std::string &dbFile);

    // Whether a format's database is all in its one file, so a copy of that
    // file is the whole library: for OneLibrary no -wal with frames in it;
    // for Engine no -journal (a write left half done, which SQLite puts
    // back from it on the next open) and no -wal with frames in it. Not
    // known counts as not. export.pdb is always one file.
    static bool isOneFile(const std::string &format, const std::string &dbFile);

private:
    void commit(bool ok);

    std::string m_format;
    std::string m_catalogPath;
    std::string m_dbFile;
    std::filesystem::path m_scratchSubdir;
    std::filesystem::path m_scratchFilename;
    std::string m_writeRoot;
    std::string m_label;
    std::uintmax_t m_existingBytes = 0;
    // The live file's last change when the copy was taken: one since means
    // something wrote it outside the copy (commit()).
    std::optional<std::filesystem::file_time_type> m_liveWrittenAt;
    std::optional<infrastructure::ScratchDirGuard> m_scratch;
    // Its databases are never flushed by SQLite; let go before the folder.
    std::optional<infrastructure::ScratchDatabaseFolder> m_scratchDb;
    int m_itemsApplied = 0;
    int m_itemsLanded = 0;  // by changes that completed
    bool m_anyItemCount = false;
    std::string m_writerKey;        // OneLibrary: where the save's writer lives
    std::string m_writerElsewhere;  // OneLibrary: a writer made on another file
    SaveContext &m_ctx;
};

// For tests: called by every session made, with its format and the
// closes per item it was given. Set only while nothing else saves.
std::function<void(const std::string &format, int closesPerItem)> &formatWriteSessionObserverForTesting();

}  // namespace seabass::gui
