// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/format_write_session.hpp"

#include <chrono>

#include <stdexcept>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/bulk_write_strategy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/log_bytes.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

std::function<void(const std::string &format, int closesPerItem)> &formatWriteSessionObserverForTesting()
{
    static std::function<void(const std::string &, int)> observer;
    return observer;
}

std::string FormatWriteSession::databaseFileFor(const std::string &format, const std::string &catalogPath)
{
    if (format == "engine") {
        return pathToGenericUtf8(pathFromUtf8(catalogPath) / "Database2" / "m.db");
    }
    if (format == "onelibrary") {
        return infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(catalogPath);
    }
    return pathToGenericUtf8(pathFromUtf8(catalogPath) / "rekordbox" / "export.pdb");
}

FormatWriteSession::FormatWriteSession(std::string format, std::string catalogPath, int itemCountHint,
                                       std::string label, SaveContext &ctx, bool anyItemCount, int closesPerItem)
    : m_format(std::move(format)),
      m_catalogPath(std::move(catalogPath)),
      m_label(std::move(label)),
      m_anyItemCount(anyItemCount),
      m_ctx(ctx)
{
    m_dbFile = databaseFileFor(m_format, m_catalogPath);
    if (m_format == "engine") {
        m_scratchSubdir = "Database2";
        m_scratchFilename = "m.db";
    } else if (m_format == "onelibrary") {
        m_scratchSubdir = "rekordbox";
        m_scratchFilename = "exportLibrary.db";
    } else {
        m_scratchSubdir = "rekordbox";
        m_scratchFilename = "export.pdb";
    }
    m_writeRoot = m_catalogPath;

    // The one backup of the database file for this whole save, whichever
    // change asked first.
    m_ctx.backupOnce(m_dbFile, m_label);

    std::error_code sizeEc;
    m_existingBytes = fs::file_size(pathFromUtf8(m_dbFile), sizeEc);
    infrastructure::BulkWriteStrategyInputs inputs;
    inputs.itemCount = itemCountHint;
    inputs.existingFileBytes = sizeEc ? 0 : m_existingBytes;
    inputs.anyItemCount = anyItemCount;
    inputs.closesPerItem = closesPerItem;
    if (closesPerItem > 0) {
        inputs.closeSeconds = infrastructure::closeSecondsOnFilesystemOf(pathFromUtf8(m_dbFile).parent_path());
    }
    if (const auto &observer = formatWriteSessionObserverForTesting()) {
        observer(m_format, closesPerItem);
    }
    // What saves measured of this stick, see SaveContext::stickWriteCosts().
    // The fold only for OneLibrary, the one format whose direct route
    // ends in one; each format its own per-edit cost.
    const SaveContext::StickWriteCosts &costs = m_ctx.stickWriteCosts();
    inputs.knownSequentialBytesPerSec = costs.readBytesPerSec;
    inputs.measuredWriteBytesPerSec = costs.measured.writeBytesPerSec;
    if (m_format == "engine") {
        inputs.measuredEditSeconds = costs.measured.engineEditSeconds;
    } else if (m_format == "onelibrary") {
        inputs.measuredEditSeconds = costs.measured.oneLibraryEditSeconds;
        inputs.measuredFoldSeconds = costs.measured.foldSeconds;
    }
    // Empty when there is no temporary folder: no room there, so direct.
    std::error_code tempEc;
    const fs::path scratchParent = fs::temp_directory_path(tempEc);
    // The copy is of the .db alone, so it is taken only while that is the
    // whole library: committed rows still in a -wal would be left out of
    // the copy and then lost under it at the commit, and a -journal beside
    // m.db is a write SQLite has to put back on the next open, which the
    // copy would not have and the commit would bury. Otherwise the save
    // writes the stick's database directly, through SQLite, which reads
    // the log and puts back the journal first.
    const bool oneFile = isOneFile(m_format, m_dbFile);
    bool useWholeFile = !sizeEc && oneFile && infrastructure::shouldUseWholeFileReplace(inputs)
        && infrastructure::hasRoomForWholeFileReplace(pathFromUtf8(m_dbFile).parent_path(), scratchParent,
                                                      m_existingBytes);

    if (useWholeFile) {
        const fs::path scratchDir = infrastructure::makeOwnFolder(
            scratchParent, "seabass-" + m_label + "-scratch-" + m_format + "-");
        m_scratch.emplace(scratchDir);
        // Nothing written to the copy has to survive a crash: it is put onto
        // the stick whole, by a durable copy of its own, at the commit. So
        // SQLite does not flush it, whichever writer opens it.
        m_scratchDb.emplace(scratchDir);
        const fs::path scratchFile = scratchDir / m_scratchSubdir / m_scratchFilename;
        fs::create_directories(scratchFile.parent_path());
        std::error_code copyEc;
        if (!infrastructure::readWhileOpen(m_dbFile, [&] {
                m_ctx.beforeScratchCopy(m_dbFile);
                return fs::copy_file(pathFromUtf8(m_dbFile), scratchFile, fs::copy_options::overwrite_existing, copyEc);
            })) {
            throw std::runtime_error("could not copy " + m_dbFile + infrastructure::lastReplaceNote()
                                     + (copyEc ? ": " + copyEc.message() : std::string()));
        }
        m_writeRoot = pathToUtf8(scratchDir);
        // From here on this save writes the scratch copy, so that is what a
        // failed change has to put back -- starting with this change.
        m_ctx.redirectWrites(m_dbFile, pathToUtf8(scratchFile));
        m_ctx.protectForThisChange(pathToUtf8(scratchFile));
        m_ctx.log().record(m_label + ": applying up to " + std::to_string(itemCountHint) + " " + m_format
                           + " update(s) to a local scratch copy first (" + pathToUtf8(m_scratchFilename) + " is "
                           + std::to_string(m_existingBytes) + " bytes)");
    } else {
        // Straight onto the stick's own database: never while the undo copy
        // running alongside the save (SaveContext::
        // startUndoCopyInBackground()) may still be reading it. Playlist
        // edits alone reach export.pdb only through the rows the save holds
        // (sharedPdbRows()), and every landing of those joins the copy
        // first (SaveContext::landHeldWrites()): nothing to wait for here.
        if (!(m_format == "rekordbox" && m_ctx.playlistEditsOnly(m_format))) {
            m_ctx.joinUndoCopy();
        }
    }

    // Items of a change that was rolled back are no longer in the copy.
    m_ctx.onChangeEnd([this](bool landed) {
        if (landed) {
            m_itemsLanded = m_itemsApplied;
        } else {
            m_itemsApplied = m_itemsLanded;
        }
    });
    if (m_format == "onelibrary") {
        // After the writer's fold, which is an ordinary finish hook
        // registered when the writer is made -- after this session.
        m_ctx.onFinishLast([this](bool ok) { commit(ok); });
    } else {
        m_ctx.onFinish([this](bool ok) { commit(ok); });
    }
}

void FormatWriteSession::noteItemApplied()
{
    ++m_itemsApplied;
    if (m_format == "engine" && writesPlaylistEditsDirectly()) {
        m_ctx.noteEngineEditDone();
    }
}

std::optional<std::uintmax_t> FormatWriteSession::walBytesOf(const std::string &dbFile)
{
    return infrastructure::logBytes(pathFromUtf8(dbFile + "-wal"));
}

bool FormatWriteSession::isOneFile(const std::string &format, const std::string &dbFile)
{
    if (format == "onelibrary") {
        return walBytesOf(dbFile) == std::optional<std::uintmax_t>(0);
    }
    if (format == "engine") {
        std::error_code ec;
        const bool journal = fs::exists(pathFromUtf8(dbFile + "-journal"), ec);
        return !ec && !journal && walBytesOf(dbFile) == std::optional<std::uintmax_t>(0);
    }
    return true;
}

void FormatWriteSession::noteOneLibraryWriterMadeOn(const std::string &dbFile)
{
    if (!m_scratch || !m_writerElsewhere.empty()) {
        return;
    }
    const std::string scratchDb = pathToUtf8(m_scratch->path / m_scratchSubdir / m_scratchFilename);
    if (application::normalizedPathKey(dbFile) != application::normalizedPathKey(scratchDb)) {
        m_writerElsewhere = dbFile;
        // What it writes there is this save's own, for the rollback to put
        // back, and no other program's change.
        m_ctx.noteWrittenBesideScratch(dbFile);
    }
}

void FormatWriteSession::commit(bool ok)
{
    if (!m_scratch) {
        return;
    }
    if (!ok && m_itemsApplied == 0) {
        m_ctx.log().record(m_label + ": nothing was applied to the " + m_format + " scratch copy; discarding it");
        return;
    }
    // A failed save goes back whole (SaveContext::rollBackSave()), so what
    // the changes before the failure put in the copy stays out of the
    // stick with the rest. A cancelled one still commits them: each landed
    // whole, and the user stopped the save, nothing went wrong with it.
    if (m_ctx.saveFailed()) {
        m_ctx.log().record(m_label + ": the save failed and goes back whole; discarding the " + m_format
                           + " scratch copy (" + std::to_string(m_itemsApplied) + " update(s))");
        return;
    }
    fs::path scratchFile = m_scratch->path / m_scratchSubdir / m_scratchFilename;
    if (m_format == "onelibrary") {
        // The copy goes onto the stick as one file, so it has to be one:
        // rows still in its -wal would not reach the stick at all. The
        // writer folded on finishing; this folds again for a writer that
        // did not get that far, and refuses what is still not folded, which
        // fails the save and puts it back whole.
        const std::string scratchDb = pathToUtf8(scratchFile);
        // The writer the save's changes wrote through has to be the one on
        // this copy. One on the stick's own file put rows there -- folded
        // by now, so no log gives them away below -- and the copy would go
        // over them.
        std::string elsewhere = m_writerElsewhere;
        if (elsewhere.empty() && !m_writerKey.empty()) {
            if (const auto *writer =
                    m_ctx.sharedIfPresent<infrastructure::onelibrary::OneLibraryCueWriter>(m_writerKey);
                writer != nullptr
                && application::normalizedPathKey(writer->dbPath()) != application::normalizedPathKey(scratchDb)) {
                elsewhere = writer->dbPath();
            }
        }
        if (!elsewhere.empty()) {
            m_ctx.log().record(m_label + ": the save's OneLibrary writer is on " + elsewhere
                               + ", not on the scratch copy; not committing the copy over it");
            throw std::runtime_error(m_label + ": the OneLibrary database on the stick was written outside the "
                                               "scratch-built copy, so the copy was not put over it");
        }
        if (walBytesOf(scratchDb) != std::optional<std::uintmax_t>(0)) {
            infrastructure::onelibrary::OneLibraryCueWriter::foldLogOf(scratchDb);
        }
        if (const auto left = walBytesOf(scratchDb); left != std::optional<std::uintmax_t>(0)) {
            m_ctx.log().record(m_label + ": the onelibrary scratch copy is not one file ("
                               + (left ? std::to_string(*left) + " bytes of log" : std::string("log unreadable"))
                               + "); not committing it");
            throw std::runtime_error(m_label + ": the scratch-built OneLibrary database could not be folded into "
                                               "one file, so it was not put on the stick");
        }
        // Nothing may have written the live database meanwhile; a log
        // beside it now is rows the copy would bury.
        const auto live = walBytesOf(m_dbFile);
        if (!live) {
            m_ctx.log().record(m_label + ": could not look at the log beside the stick's exportLibrary.db; not "
                                         "committing the onelibrary scratch copy over it");
            throw std::runtime_error(m_label + ": Seabass could not tell whether the OneLibrary database on the stick "
                                               "has a write-ahead log (" + m_dbFile + "-wal), so the scratch-built "
                                               "copy was not put over it. Check the stick, then save again.");
        }
        if (*live != 0) {
            m_ctx.log().record(m_label + ": the stick's exportLibrary.db has a log beside it; not committing the "
                                         "onelibrary scratch copy over it");
            throw std::runtime_error(m_label + ": the OneLibrary database on the stick changed during the save, so "
                                               "the scratch-built copy was not put over it");
        }
    }
    const auto commitStarted = std::chrono::steady_clock::now();
    const std::uint64_t waitsBefore = infrastructure::openFileWaits();
    // Nor may anything have written the live file itself since the copy was
    // taken, and the copy would go over what was written: commitScratchCopy()
    // looks right before every try to replace it. A filesystem that keeps
    // the time coarsely (FAT: two seconds) can miss a write of the same size
    // and first bytes within that span; the checks above are what catch a
    // writer of this save.
    if (!m_ctx.commitScratchCopy(pathToUtf8(scratchFile), m_dbFile)) {
        const std::string open = infrastructure::lastReplaceNote() + m_ctx.notLookedAtNote();
        if (m_ctx.changedByOthers(m_dbFile)) {
            m_ctx.log().record(m_label + ": the stick's " + pathToUtf8(m_scratchFilename)
                               + " was written since the scratch copy was taken; not committing the " + m_format
                               + " scratch copy over it");
            throw std::runtime_error(m_label + ": the " + m_format
                                     + " database on the stick changed during the save, so the scratch-built copy "
                                       "was not put over it" + open);
        }
        m_ctx.log().record(m_label + ": FAILED to commit the " + m_format + " scratch copy back onto the stick" + open);
        throw std::runtime_error(m_label + ": failed to commit the scratch-built " + m_format
                                 + " database back onto the stick" + open);
    }
    {
        std::error_code ec;
        const auto committed = fs::file_size(scratchFile, ec);
        if (!ec && infrastructure::openFileWaits() == waitsBefore) {
            m_ctx.noteWriteMeasured(
                committed,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - commitStarted).count());
        }
    }
    if (m_format == "onelibrary") {
        // A 0-byte -wal and a -shm beside the live file index the database
        // the copy just replaced. Nothing of this save has the live file
        // open now -- its one writer is on the copy (checked above) and has
        // closed, catalog reads close as they finish -- so they go, and
        // the stick's library is the one file the copy was. A -wal with
        // frames in it is left alone: the check above refused that before
        // the copy went anywhere.
        //
        // The look and the removal are two steps, so a program that opened
        // the file between them would lose its -wal and -shm under it.
        // Nothing of Seabass does, and the save assumes nothing else
        // writes the stick while it runs. The -shm goes without a look of
        // its own: it only indexes the -wal, and a reader that finds none
        // builds it again.
        if (walBytesOf(m_dbFile) == std::optional<std::uintmax_t>(0)) {
            std::error_code ec;
            fs::remove(pathFromUtf8(m_dbFile + "-wal"), ec);
            fs::remove(pathFromUtf8(m_dbFile + "-shm"), ec);
        }
    }
    m_ctx.log().record(m_label + ": committed the " + m_format + " scratch copy ("
                       + std::to_string(m_itemsApplied) + " update(s)) back onto the stick");
}

}  // namespace seabass::gui
