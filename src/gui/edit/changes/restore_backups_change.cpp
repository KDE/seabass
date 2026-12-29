// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/restore_backups_change.hpp"

#include <QRegularExpression>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <filesystem>
#include <set>
#include <system_error>

#include "application/path_key.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/stick_containment.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/time_tells.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"

#include <QElapsedTimer>
#include <QStringList>

#include <chrono>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_activity.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

namespace seabass::gui
{

RestoreBackupsChange::RestoreBackupsChange(std::vector<UndoableBackup> backups,
                                           std::optional<UndoFingerprints> after, QString stickName)
    : m_backups(std::move(backups)), m_after(std::move(after)), m_stickName(std::move(stickName))
{
}

namespace
{
// Every file `backups` name: those they put back or remove and, with `moved`,
// both places of each they move back.
std::vector<std::string> filesNamedBy(const std::vector<UndoableBackup> &backups, bool moved)
{
    std::vector<std::string> files;
    std::set<std::string> seen;
    const auto take = [&](const std::string &file) {
        if (!file.empty() && seen.insert(file).second) {
            files.push_back(file);
        }
    };
    for (const UndoableBackup &backup : backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != backup.id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.filePaths) {
                take(file);
            }
            for (const std::string &file : record.absentPaths) {
                take(file);
            }
            for (const auto &[from, to] : record.movedPaths) {
                if (moved) {
                    take(from);
                    take(to);
                }
            }
        }
    }
    return files;
}

}  // namespace

std::vector<std::string> recordFilesOf(const std::vector<UndoableBackup> &backups)
{
    return filesNamedBy(backups, true);
}

UndoFingerprints afterFingerprintsOf(const std::vector<std::string> &files, SaveContext &ctx)
{
    namespace fs = std::filesystem;
    UndoFingerprints prints;
    for (const std::string &file : files) {
        // A WAL database's -shm is no data: any reader writes to it.
        if (file.ends_with("-shm")) {
            continue;
        }
        infrastructure::UndoFingerprint print = infrastructure::undoFingerprintUnknown();
        try {
            const fs::path path = infrastructure::longPathSafe(pathFromUtf8(file));
            // Taken from what Seabass wrote, as long as the file is still
            // as it was once written: same size and time. A file Seabass
            // wrote that no longer is (something else wrote it during the
            // save) is not taken in: nothing vouches for it, and the undo
            // refuses as "cannot tell". None of the save's own steps writes
            // a file after its writer without telling the save (a move or
            // a removal forgets it, a put-back notes it again). A database
            // is written in place by SQLite, so it is read back, as is a
            // file with no write noted (moved, or backed up and not
            // written) and one no longer there.
            const auto written = infrastructure::undoReadsBack(path) ? std::nullopt : ctx.writtenFile(file);
            std::error_code ec;
            const bool there = written && infrastructure::existsAsWindowsSaysIt(path, ec) && !ec;
            const std::uintmax_t size = there ? fs::file_size(path, ec) : 0;
            const fs::file_time_type modified = there && !ec ? fs::last_write_time(path, ec) : fs::file_time_type{};
            if (there && !ec && size == written->size && modified == written->modified) {
                print = infrastructure::undoFingerprintOfWritten(pathFromUtf8(file), size, modified, written->whole,
                                                                 written->ends);
            } else if (there || (written && ec)) {
                ctx.log().record("undo: " + file + " is not as this save wrote it, so it cannot be vouched for");
            } else {
                print = infrastructure::undoFingerprintOf(pathFromUtf8(file));
            }
        } catch (...) {
            // A pull just now: nothing vouches for it, so the undo refuses
            // as "cannot tell" rather than go on unchecked.
        }
        prints.insert_or_assign(application::normalizedPathKey(file), std::move(print));
    }
    // Without the stick every file reads as absent. That is not how the save
    // left it: nothing vouches for such a file, and the undo looks at the file
    // itself, or asks (#619).
    if (ctx.stickWentBeforeTheEnd()) {
        for (auto &[key, print] : prints) {
            if (!print.present) {
                print = infrastructure::undoFingerprintUnknown();
            }
        }
    }
    return prints;
}

namespace
{
// What whatTheFileIs() calls every file in Seabass's own folder on the
// stick: their names (a hash, mostly) say nothing to a person. named()
// leaves out the place, which its sentences add.
const QString OwnNotesOnThisStick = QStringLiteral("Seabass's own notes on this stick");
const QString OwnNotes = QStringLiteral("Seabass's own notes");

// What a file of the stick belongs to, for a refusal: "the rekordbox
// library", "the Engine library", Seabass's own notes, or the file itself
// by its place on the stick.
QString whatTheFileIs(const std::string &file, const std::string &stickRoot)
{
    const std::string generic = pathToGenericUtf8(pathFromUtf8(file));
    // A song is itself, wherever it lies: Engine keeps the ones it
    // imported under Engine Library/Music.
    const bool song = infrastructure::undoComparesByEnds(pathFromUtf8(file), std::numeric_limits<std::uintmax_t>::max());
    const bool library = !song && generic.find("/Engine Library/Music/") == std::string::npos;
    if (library && generic.find("/PIONEER/") != std::string::npos) {
        return QStringLiteral("the rekordbox library");
    }
    if (library && generic.find("/Engine Library/") != std::string::npos) {
        return QStringLiteral("the Engine library");
    }
    if (!song && !stickRoot.empty()
        && application::pathIsAtOrUnder(file, pathToUtf8(infrastructure::paths::stickDir(pathFromUtf8(stickRoot))))) {
        return OwnNotesOnThisStick;
    }
    std::string shown = generic;
    const std::string root = stickRoot.empty() ? std::string() : pathToGenericUtf8(pathFromUtf8(stickRoot));
    if (!root.empty() && shown.rfind(root, 0) == 0) {
        shown = shown.substr(root.size());
        while (!shown.empty() && shown.front() == '/') {
            shown.erase(shown.begin());
        }
    }
    return QStringLiteral("the file %1").arg(QString::fromStdString(shown));
}

// "the rekordbox library", "the rekordbox and Engine libraries", "the
// Engine library and the file X", "the file X and 1 other file", in that
// order; Seabass's own notes last, once and in the plural.
QString named(const QStringList &things, bool *plural = nullptr)
{
    QStringList libraries;
    QStringList files;
    const bool ownNotes = things.contains(OwnNotesOnThisStick);
    for (const QString &thing : things) {
        if (thing == OwnNotesOnThisStick) {
            continue;
        }
        if (thing.endsWith(QStringLiteral(" library"))) {
            if (!libraries.contains(thing)) {
                libraries << thing;
            }
        } else if (!files.contains(thing)) {
            files << thing;
        }
    }
    std::sort(libraries.begin(), libraries.end(), [](const QString &a, const QString &b) {
        return a.contains(QStringLiteral("rekordbox")) && !b.contains(QStringLiteral("rekordbox"));
    });
    if (plural) {
        *plural = ownNotes || libraries.size() + files.size() > 1;
    }
    QStringList parts;
    if (libraries.size() == 2) {
        parts << QStringLiteral("the rekordbox and Engine libraries");
    } else if (!libraries.isEmpty()) {
        parts << libraries.first();
    }
    if (files.size() == 1) {
        parts << files.first();
    } else if (files.size() > 1) {
        // "2 analysis files" is two of them; any other begins with a word.
        int others = 0;
        for (const QString &file : files.mid(1)) {
            others += std::max(1, file.section(QLatin1Char(' '), 0, 0).toInt());
        }
        parts << (others == 1 ? QStringLiteral("%1 and 1 other file").arg(files.first())
                              : QStringLiteral("%1 and %2 other files").arg(files.first()).arg(others));
    }
    if (ownNotes) {
        parts << OwnNotes;
    }
    return parts.size() == 3 ? QStringLiteral("%1, %2 and %3").arg(parts[0], parts[1], parts[2])
                             : parts.join(QStringLiteral(" and "));
}
}  // namespace

QString namedOnStick(const std::vector<std::string> &files, const std::string &stickRoot, bool *plural)
{
    QStringList things;
    for (const std::string &file : files) {
        things << whatTheFileIs(file, stickRoot);
    }
    return named(things, plural);
}

std::string RestoreBackupsChange::stickRootOfBackups() const
{
    std::string stickRoot;
    for (const UndoableBackup &backup : m_backups) {
        stickRoot = backup.stickRoot.isEmpty()
            ? infrastructure::backup::stickRootForBackupDir(backup.backupDir.toStdString())
            : backup.stickRoot.toStdString();
        if (!stickRoot.empty()) {
            break;
        }
    }
    return stickRoot;
}

namespace
{
// `carryOn`: Carry On's put-back, whose session says the rest of the sentence.
ChangeOutcome cancelledWhileChecking(SaveContext &ctx, bool carryOn = false)
{
    ctx.log().record("undo: cancelled while comparing the stick, nothing restored");
    ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
    if (carryOn) {
        return ChangeOutcome::failure(QStringLiteral("it was cancelled while it checked the stick, before it changed anything"));
    }
    return ChangeOutcome::failure(QStringLiteral(
        "Undo Last Save was cancelled while it checked the stick, before it restored anything. Press Undo "
        "Last Save again to undo that save."));
}

// What is needed rounded up and what is free down, so the two never read
// the same.
QString tenthsOfMegabytes(std::uint64_t bytes, bool up)
{
    constexpr std::uint64_t Tenth = 1024 * 1024 / 10;
    const std::uint64_t tenths = bytes / Tenth + (up ? 1 : 0);
    return QStringLiteral("%1.%2").arg(tenths / 10).arg(tenths % 10);
}
}  // namespace

std::optional<ChangeOutcome> RestoreBackupsChange::refusalForAPull(SaveContext &ctx, const std::string &stickRoot) const
{
    // Asked of the records, on the stick and read a moment ago, rather
    // than of its folder: a mount point that lingers after a pull is still
    // a folder, and every file in it reads as absent. The save's own pull
    // signal too: a cache may still answer for the records a moment after
    // a pull.
    bool recordsThere = true;
    for (const UndoableBackup &backup : m_backups) {
        recordsThere = recordsThere
                       && infrastructure::backup::FilesystemBackupStore(backup.backupDir.toStdString())
                              .isRestorable(backup.id.toStdString());
    }
    std::error_code ec;
    if (!recordsThere || ctx.stickWentAway()
        || (!stickRoot.empty() && !std::filesystem::is_directory(pathFromUtf8(stickRoot), ec))) {
        ctx.log().record("undo: refused, the stick or its backups folder is not there to compare its files");
        ctx.setUndoRefusal(SaveContext::UndoRefusal::StickGone);
        return ChangeOutcome::failure(QStringLiteral(
            "The stick, or its backups folder, is not there, so Undo Last Save could not check it. Nothing was "
            "restored: check that the stick is plugged in and press Undo Last Save again."));
    }
    return std::nullopt;
}

QString RestoreBackupsChange::closeProgram(const std::string &name)
{
    return name == "another program" ? QString(CloseThatProgram)
                                     : QStringLiteral(" Close %1, then press Undo Last Save again.").arg(QString::fromStdString(name));
}

void RestoreBackupsChange::removeCloseProgram(QString &error)
{
    static const QRegularExpression close(QStringLiteral(" Close .*?, then press Undo Last Save again\\."));
    error.remove(close);
}

RestoreBackupsChange::TimeWaited RestoreBackupsChange::waitUntilTimeTells(SaveContext &ctx, const std::string &stickRoot,
                                                                         const std::vector<std::string> &files,
                                                                         std::chrono::milliseconds mayWait) const
{
    using Clock = infrastructure::TimeTells::Clock;
    ctx.status(QStringLiteral("Making sure that nothing is still writing to the stick"));
    infrastructure::TimeTells time(files);
    const Clock::time_point began = Clock::now();
    const auto waited = [began] { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began); };
    // Carry On's session has its own words for what to do then.
    const auto pull = [&]() -> std::optional<ChangeOutcome> {
        auto refusal = refusalForAPull(ctx, stickRoot);
        if (refusal && m_keepWrittenTimes) {
            ctx.setUndoRefusal(SaveContext::UndoRefusal::None);
            return ChangeOutcome::failure(QStringLiteral("the stick was taken out"));
        }
        return refusal;
    };
    TimeWaited out;
    out.tells = time.lookAgain();
    while (!out.tells && time.held().empty() && waited() < mayWait) {
        if (ctx.cancel().cancelled()) {
            out.stop = cancelledWhileChecking(ctx, m_keepWrittenTimes);
            return out;
        }
        if ((out.stop = pull())) {
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        out.tells = time.lookAgain();
    }
    out.took = waited();
    out.changed = time.changed();
    out.held = time.held();
    if (!out.held.empty()) {
        out.heldBy = time.heldBy();
    }
    out.ahead = time.timesAhead();
    ctx.log().record("undo: waited " + std::to_string(out.took.count()) + " ms until the time of " + std::to_string(files.size())
                     + " file(s) that do not read could tell a write" + (out.tells ? "" : ", in vain")
                     + (out.changed ? "; written meanwhile" : "")
                     + (out.held.empty() ? "" : "; " + out.heldBy + " has " + out.held + " open"));
    out.stop = pull();
    return out;
}

std::optional<ChangeOutcome> RestoreBackupsChange::refusalOrQuestion(SaveContext &ctx, bool librariesOnly,
                                                                       std::chrono::milliseconds mayWait) const
{
    namespace fs = std::filesystem;
    using infrastructure::UndoFingerprintKind;
    using infrastructure::UndoFingerprintVerdict;
    const std::string stickRoot = stickRootOfBackups();
    // What the records say, oldest first: the files the save backed up,
    // those it noted absent before it, and for each file the record the
    // undo ends on (the oldest that names it).
    std::set<std::string> absentBefore;
    std::map<std::string, std::size_t> endsOn;  // key -> index into m_backups
    std::vector<std::string> files;
    std::set<std::string> listed;
    const auto take = [&](const std::string &file) {
        if (!file.empty() && !file.ends_with("-shm") && listed.insert(application::normalizedPathKey(file)).second) {
            files.push_back(file);
        }
    };
    for (std::size_t r = 0; r < m_backups.size(); ++r) {
        infrastructure::backup::FilesystemBackupStore store(m_backups[r].backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != m_backups[r].id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.filePaths) {
                endsOn.try_emplace(application::normalizedPathKey(file), r);
                take(file);
            }
            for (const std::string &file : record.absentPaths) {
                absentBefore.insert(application::normalizedPathKey(file));
                take(file);
            }
            for (const auto &[from, to] : record.movedPaths) {
                take(from);
                take(to);
            }
        }
    }
    // A database is its -wal and -journal too, whether a record names them
    // or not: a player's commits may sit just there.
    for (std::size_t i = 0, n = files.size(); i < n; ++i) {
        if (!files[i].ends_with("-wal") && !files[i].ends_with("-journal")) {
            take(files[i] + "-wal");
            take(files[i] + "-journal");
        }
    }
    std::erase_if(files, [&](const std::string &file) {
        return untouched(file) || (librariesOnly && !infrastructure::isLibraryFile(file));
    });
    // Each record opened once for the whole check.
    std::vector<std::optional<infrastructure::backup::FilesystemBackupStore::BackedUpReader>> readers(m_backups.size());
    const auto endBytesHash = [&](const std::string &key, const std::string &file) -> std::optional<std::string> {
        const auto at = endsOn.find(key);
        if (at == endsOn.end()) {
            return std::nullopt;
        }
        auto &reader = readers[at->second];
        if (!reader) {
            reader = infrastructure::backup::FilesystemBackupStore(m_backups[at->second].backupDir.toStdString())
                         .backedUpReader(m_backups[at->second].id.toStdString());
        }
        const auto bytes = (*reader)(file);
        if (!bytes) {
            return std::nullopt;
        }
        infrastructure::hashing::Sha256 sha;
        sha.update(*bytes);
        return infrastructure::hashing::toHex(sha.finish());
    };
    const auto wroteWhole = [&](const std::string &key, const std::string &whole) {
        const auto it = m_writes.wholes.find(key);
        return it != m_writes.wholes.end() && std::find(it->second.begin(), it->second.end(), whole) != it->second.end();
    };
    // A full fingerprint: of every byte, or of a song's ends with its time
    // (and its whole hash once the time moved). A database's first page
    // with its time proves nothing after a cut-off run; after a finished save
    // it is what every undo goes by.
    std::optional<std::string> wholeNow;  // of the file being looked at, once it is read
    const auto fullySame = [this, &wholeNow](const infrastructure::UndoFingerprint &known, const fs::path &file) {
        return (!m_cutOffMode || known.kind != UndoFingerprintKind::FirstPage) && !known.changedSince
               && infrastructure::compareUndoFingerprintWithFile(known, file, &wholeNow) == UndoFingerprintVerdict::Same;
    };

    QStringList unreadable;
    UndoAsked ask;
    std::set<std::string> knownChanged;  // asked keys marked changed for good
    std::set<std::string> damagedKeys;   // asked keys that do not read (#428)
    QStringList damaged;                 // what they are
    std::vector<std::string> damagedLibraries;  // the library files of them, their paths
    int analysisFiles = 0;               // and how many analysis files, not among them yet
    bool addedDamaged = false;           // one of them is a file that save made
    std::vector<std::string> log;
    QElapsedTimer sinceSaid;
    sinceSaid.start();
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::string &file = files[i];
        if (ctx.cancel().cancelled()) {
            return cancelledWhileChecking(ctx);
        }
        if (i == 0 || sinceSaid.elapsed() >= 1000) {
            ctx.status(QStringLiteral("Checking that nothing changed on the stick since that save (%1 of %2 files)")
                           .arg(i + 1)
                           .arg(files.size()));
            sinceSaid.restart();
        }
        wholeNow.reset();
        const std::string key = application::normalizedPathKey(file);
        const fs::path path = pathFromUtf8(file);
        const bool log_ = file.ends_with("-wal") || file.ends_with("-journal");
        const infrastructure::UndoFingerprint *known = nullptr;
        if (m_after) {
            if (const auto it = m_after->find(key); it != m_after->end()) {
                known = &it->second;
            }
        }
        const bool marked = known && known->changedSince;
        // Unknown for good: asked about, whatever it matches (#413).
        const bool unknownForGood = known && known->unknownSince;
        std::error_code ec;
        const bool there = infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(path), ec);
        if (ec || infrastructure::unreadableForTesting(file)) {
            unreadable << whatTheFileIs(file, stickRoot);
            log.push_back("unreadable " + file);
            continue;
        }
        UndoAskedFile now;
        now.present = there;
        // After a finished save: whether its size, its time or a log that was
        // not beside its database says that it was written since. Of a file
        // that does not read nothing else can (#519).
        const auto writtenSince = [&] {
            if (m_cutOffMode || !m_after || !there) {
                return false;
            }
            if (log_) {
                const auto of = m_after->find(application::normalizedPathKey(file.substr(0, file.rfind('-'))));
                return of != m_after->end() && of->second.present && of->second.readable
                    && (file.ends_with("-wal") ? of->second.wal : of->second.journal).empty();
            }
            return known && known->present && known->readable
                && (known->size != now.size
                    || (known->modified != now.modified && !infrastructure::onlyAZoneShift(known->modified, now.modified)));
        };
        // It did not read. Asked about when it is damaged, not held open, and
        // the undo replaces or removes it; refused otherwise (#428).
        const auto didNotRead = [&] {
            const std::string of = log_ ? application::normalizedPathKey(file.substr(0, file.rfind('-'))) : key;
            const bool added = absentBefore.contains(key) && !endsOn.contains(key);
            const std::string damage = added || endsOn.contains(key) || endsOn.contains(of)
                ? infrastructure::damageReading(file)
                : std::string();
            const QString thing = whatTheFileIs(file, stickRoot);
            if (damage.empty()) {
                unreadable << thing;
                log.push_back("unreadable " + file);
                return;
            }
            now.damaged = true;
            if (infrastructure::isLibraryFile(file)) {
                now.timeAhead = infrastructure::timeIsWellAhead(now.modified);
                damagedLibraries.push_back(file);
            }
            ask.emplace(key, now);
            if (marked || writtenSince()) {
                knownChanged.insert(key);
            }
            damagedKeys.insert(key);
            // One analysis file is not the library.
            const bool analysis = infrastructure::isAnalysisFilePath(file) && file.find("USBANLZ") != std::string::npos;
            analysisFiles += analysis ? 1 : 0;
            if (!analysis) {
                damaged << thing;
            }
            addedDamaged = addedDamaged || (added && (analysis || thing.startsWith(QStringLiteral("the file "))));
            log.push_back("damaged " + file + " (" + damage + ")");
        };
        bool proven = false;
        if (!there) {
            // Absent where the records noted it absent before the save, or
            // as the last finished save left it (the old name of a song it
            // moved, #442), or a move of Seabass's took it away; no log is
            // no log.
            proven = log_ || absentBefore.contains(key) || (known && fullySame(*known, path));
            for (const auto &[from, to] : m_writes.moves) {
                proven = proven || application::normalizedPathKey(from) == key;
            }
        } else if (log_ && !infrastructure::sidecarHasContent(path)) {
            proven = true;  // an empty log is none
        } else {
            now.size = fs::file_size(infrastructure::longPathSafe(path), ec);
            if (!ec) {
                now.modified = infrastructure::lastWriteTime(infrastructure::longPathSafe(path), ec);
            }
            if (ec) {
                unreadable << whatTheFileIs(file, stickRoot);
                log.push_back("unreadable " + file);
                continue;
            }
            // As the last finished save left it, or a song a cut-off run
            // copied, while its time stands: no read of the whole.
            proven = known && fullySame(*known, path);
            // A log is compared with its database, whose fingerprint has it.
            if (!m_cutOffMode && m_after && log_ && !proven) {
                const std::string database = file.substr(0, file.rfind('-'));
                const auto of = m_after->find(application::normalizedPathKey(database));
                proven = of != m_after->end()
                    && infrastructure::compareUndoFingerprintWithFile(of->second, pathFromUtf8(database))
                        == UndoFingerprintVerdict::Same;
            }
            if (const auto it = m_writes.landed.find(key); !proven && it != m_writes.landed.end()) {
                for (const auto &landed : it->second) {
                    proven = proven || fullySame(landed, path);
                }
            }
            if (!proven || marked || m_uncopied.contains(key)) {
                const auto whole = wholeNow ? wholeNow : infrastructure::undoWholeHashOfFile(path);
                if (!whole || m_uncopied.contains(key)) {
                    didNotRead();
                    continue;
                }
                now.whole = *whole;
                // Something Seabass wrote, whole; what the undo ends on
                // (putting the same back loses nothing); moved there by a
                // run from a name it wrote, or left there by the last
                // finished save.
                proven = proven || wroteWhole(key, *whole) || endBytesHash(key, file) == *whole;
                for (const auto &[from, to] : m_writes.moves) {
                    if (proven || application::normalizedPathKey(to) != key) {
                        continue;
                    }
                    const std::string fromKey = application::normalizedPathKey(from);
                    proven = wroteWhole(fromKey, *whole);
                    if (!proven && m_after) {
                        if (const auto atFrom = m_after->find(fromKey); atFrom != m_after->end()) {
                            proven = fullySame(atFrom->second, path);
                        }
                    }
                }
            }
        }
        // A file known to have changed since is never proven, whatever it
        // matches: the player's work may be in what it matches.
        if (proven && !marked && !unknownForGood) {
            continue;
        }
        const bool changed = marked || writtenSince();
        if (changed) {
            knownChanged.insert(key);
        }
        if (there && now.whole.empty()) {
            const auto whole = wholeNow ? wholeNow : infrastructure::undoWholeHashOfFile(path);
            if (!whole) {
                didNotRead();
                continue;
            }
            now.whole = *whole;
        }
        ask.emplace(key, now);
        log.push_back((changed ? "changed since " : "not proven ") + file);
    }
    if (unreadable.isEmpty() && ask.empty()) {
        return std::nullopt;
    }
    const std::string afterWhat = m_cutOffMode ? "after a cut-off run" : "after a finished save";
    if (analysisFiles > 0) {
        damaged << (analysisFiles == 1 ? QStringLiteral("an analysis file")
                                       : QStringLiteral("%1 analysis files").arg(analysisFiles));
    }
    if (auto pull = refusalForAPull(ctx, stickRoot)) {
        return pull;
    }
    const QString on = m_stickName.isEmpty() ? QStringLiteral("the stick") : m_stickName;
    if (!unreadable.isEmpty()) {
        std::string joined;
        for (const std::string &line : log) {
            joined += (joined.empty() ? "" : "; ") + line;
        }
        ctx.log().record("undo: refused " + afterWhat + ", a file could not be read: " + joined);
        // The offer stays: nothing tells the stick changed.
        ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
        bool plural = false;
        const QString what = named(unreadable, &plural);
        if (!m_cutOffMode) {
            return ChangeOutcome::failure(
                QStringLiteral("Undo Last Save did not restore anything: Seabass could not read %1 on %2 to check that "
                               "nothing was written to %3 since that save. Close any program that may have %3 open, then "
                               "press Undo Last Save again. A damaged file may stay unreadable: if you have a full "
                               "backup of this stick from before the save, you can restore it in Manage Backups.")
                    .arg(what, on, plural ? QStringLiteral("them") : QStringLiteral("it")));
        }
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save did not restore anything: Seabass could not read %1 on %2. Close any "
                           "program that may have %3 open, then press Undo Last Save again. A file the stick's "
                           "removal damaged may stay unreadable: if you have a full backup of this stick from "
                           "before the save, you can restore it in Manage Backups.")
                .arg(what, on, plural ? QStringLiteral("them") : QStringLiteral("it")));
    }
    // Before the question, and again after the yes: a stick that is failing or
    // half pulled out gives read errors too, and nothing is replaced on it.
    // The backup is read whole for that, which takes a while on a big library.
    if (!damaged.isEmpty()) {
        ctx.status(QStringLiteral("Checking that the rest of the stick can be read"));
    }
    if (!damaged.isEmpty()
        && !restOfStickReads(infrastructure::backup::FilesystemBackupStore(m_backups.front().backupDir.toStdString())
                                 .archiveFileOf(m_backups.front().id.toStdString()),
                             ctx.rekordboxPath().toStdString(), ctx.enginePath().toStdString(), damagedKeys)) {
        if (auto pull = refusalForAPull(ctx, stickRoot)) {
            return pull;
        }
        ctx.log().record("undo: refused " + afterWhat + ", a file and the rest of the stick do not read");
        ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
        bool several = false;
        const QString what = named(damaged, &several);
        return ChangeOutcome::failure(
            QStringLiteral("Seabass can't read %1 on %2%3, so the stick itself "
                           "may be failing or not plugged in properly. Nothing was changed. Take the stick out and plug "
                           "it in again, then press Undo Last Save again. If this comes back, check the stick for errors.")
                .arg(what, on, several ? QString() : QStringLiteral(", and another file there doesn't read either")));
    }
    // The yes covers what was written until it is given. What is written after
    // it has to show, and of a file that does not read only the time can tell.
    std::erase_if(damagedLibraries, [&](const std::string &file) {
        const UndoAskedFile &is = ask.at(application::normalizedPathKey(file));
        const auto allowed = m_allowedOver.find(application::normalizedPathKey(file));
        return !infrastructure::timeMayHideAWrite(is.modified)
               || (is.timeAhead && allowed != m_allowedOver.end() && allowed->second == is);
    });
    if (!damagedLibraries.empty()) {
        TimeWaited waited = waitUntilTimeTells(ctx, stickRoot, damagedLibraries, mayWait);
        if (waited.stop) {
            return std::move(waited.stop);
        }
        if (!waited.held.empty()) {
            ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
            return ChangeOutcome::failure(QStringLiteral("Undo Last Save did not restore anything: %1 has %2 open.%3")
                                              .arg(QString::fromStdString(waited.heldBy), namedOnStick({waited.held}, stickRoot),
                                                   closeProgram(waited.heldBy)));
        }
        const std::chrono::milliseconds left = mayWait - std::max(waited.took, std::chrono::milliseconds(1000));
        if (!waited.tells || (waited.changed && left.count() <= 0)) {
            ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
            return ChangeOutcome::failure(
                QStringLiteral("Undo Last Save did not restore anything: Seabass can't read %1 on %2, and can't tell yet "
                               "whether another program is still writing there. Close any program that uses the stick, wait a "
                               "few seconds, then press Undo Last Save again.")
                    .arg(named(damaged), on));
        }
        if (waited.changed) {
            // What is asked about is what is there now.
            return refusalOrQuestion(ctx, librariesOnly, left);
        }
        for (const std::string &file : damagedLibraries) {
            UndoAskedFile &is = ask.at(application::normalizedPathKey(file));
            is.timeAhead = infrastructure::timeIsWellAhead(is.modified);
        }
    }
    // The yes counts for the content it was given to, and only if nothing
    // else came up since: asked again otherwise.
    bool allAllowed = true;
    for (const auto &[key, state] : ask) {
        const auto allowed = m_allowedOver.find(key);
        allAllowed = allAllowed && allowed != m_allowedOver.end() && allowed->second == state;
    }
    if (allAllowed) {
        ctx.noteWentOverAYes();
        ctx.log().record("undo: " + afterWhat + ", goes on over " + std::to_string(ask.size())
                         + " file(s) the person said yes to");
        return std::nullopt;
    }
    std::string joined;
    for (const std::string &line : log) {
        joined += (joined.empty() ? "" : "; ") + line;
    }
    ctx.log().record("undo: asks " + afterWhat + ": " + joined);
    // What is shown: a library once, however many of its files; songs and
    // other files by their name alone, with their folder only where two
    // shown would read the same. What the person knows comes first,
    // Seabass's own notes last.
    struct Shown {
        QString thing;
        QString name;  // file name, "" for a library
        QString path;  // from the stick's root
        bool changed;
    };
    std::vector<Shown> shown;
    for (const std::string &file : files) {
        const std::string key = application::normalizedPathKey(file);
        if (!ask.contains(key)) {
            continue;
        }
        const bool changed = knownChanged.contains(key);
        const QString thing = whatTheFileIs(file, stickRoot);
        const bool library = !thing.startsWith(QStringLiteral("the file "));
        const bool log_ = file.ends_with("-wal") || file.ends_with("-journal");
        if (!changed
            && (damagedKeys.contains(key)
                || (log_ && damagedKeys.contains(application::normalizedPathKey(file.substr(0, file.rfind('-'))))))) {
            continue;  // said as damaged, itself or as the log of a database that is
        }
        const auto same = std::find_if(shown.begin(), shown.end(), [&](const Shown &s) { return s.thing == thing; });
        if (same != shown.end()) {
            same->changed = same->changed || changed;
            continue;
        }
        shown.push_back({thing, library ? QString() : QString::fromStdString(pathToUtf8(pathFromUtf8(file).filename())),
                         library ? QString() : thing.mid(9), changed});
    }
    const auto rank = [](const Shown &s) {
        if (s.thing == OwnNotesOnThisStick) {
            return 3;
        }
        if (!s.name.isEmpty()) {
            return 2;
        }
        return s.thing.contains(QStringLiteral("rekordbox")) ? 0 : 1;
    };
    std::stable_sort(shown.begin(), shown.end(), [&](const Shown &a, const Shown &b) { return rank(a) < rank(b); });
    const auto label = [&](const Shown &s) {
        if (s.name.isEmpty()) {
            return s.thing;
        }
        const int alike = std::count_if(shown.begin(), shown.end(), [&](const Shown &o) { return o.name == s.name; });
        return alike > 1 ? s.path : s.name;
    };
    QStringList changedThings;
    QStringList unknownThings;
    for (const Shown &s : shown) {
        (s.changed ? changedThings : unknownThings) << label(s);
    }
    // Three by name, then how many more; Seabass's own notes, always the
    // last, are said beside them and not counted.
    const auto list = [](QStringList things) {
        const bool ownNotes = things.last() == OwnNotesOnThisStick;
        const int named = things.size() - (ownNotes ? 1 : 0);
        if (named > 3) {
            things = things.mid(0, 3) << QStringLiteral("%1 more").arg(named - 3);
            if (ownNotes) {
                things << OwnNotesOnThisStick;
            }
        }
        const QString last = things.takeLast();
        return things.isEmpty() ? last : QStringLiteral("%1 and %2").arg(things.join(QStringLiteral(", ")), last);
    };
    const auto areMany = [](const QStringList &things) {
        return things.size() > 1 || things.contains(OwnNotesOnThisStick);
    };
    const QString after = !m_cutOffMode ? QStringLiteral("after that save")
        : m_undoCutOff                  ? QStringLiteral("after Undo Last Save stopped halfway")
                                        : QStringLiteral("after the interrupted save");
    QStringList paragraphs;
    // First, as it is what only the person can know (#600).
    const QString leaveIt =
        QStringLiteral(" If you have used this stick in another Seabass since, choose Leave as it is.");
    if (m_note == infrastructure::backup::NoteNames::Gone) {
        paragraphs << QStringLiteral("Seabass's note of the save to be undone is no longer on the stick. Either the stick lost "
                                     "it when it was taken out, or that save was undone in another Seabass.")
                          + leaveIt;
    } else if (m_note == infrastructure::backup::NoteNames::Damaged) {
        paragraphs << QStringLiteral("Seabass's note of the save to be undone can't be read any more. It may have been damaged "
                                     "when the stick was taken out.")
                          + leaveIt;
    }
    if (!damaged.isEmpty()) {
        bool plural = false;
        const QString what = named(damaged, &plural);
        const QString them = plural || analysisFiles > 1 ? QStringLiteral("them") : QStringLiteral("it");
        // Nobody can tell what damaged it after a save that finished.
        const QString why = !m_cutOffMode
            ? (them == QLatin1String("it") ? QStringLiteral("It is damaged.") : QStringLiteral("They are damaged."))
            : QStringLiteral("%1 may have damaged %2.")
                  .arg(m_undoCutOff ? QStringLiteral("The Undo Last Save that stopped halfway")
                                    : QStringLiteral("The interrupted save"),
                       them);
        paragraphs << QStringLiteral("Seabass can't read %1 any more. %2 Seabass can replace %3 from "
                                     "the backup%4, but can't keep a copy of what is there now.")
                          .arg(what, why, them,
                               addedDamaged ? QStringLiteral(", or remove %1 if that save added %1").arg(them) : QString());
    }
    if (!changedThings.isEmpty()) {
        QString first = QStringLiteral("%1 %2 changed %3, by a player or another program.")
                            .arg(list(changedThings),
                                 areMany(changedThings) ? QStringLiteral("were") : QStringLiteral("was"), after);
        first[0] = first[0].toUpper();
        paragraphs << first;
    }
    if (!unknownThings.isEmpty()) {
        paragraphs << QStringLiteral("Seabass can't tell whether %1 changed%2: %3.")
                          .arg(areMany(unknownThings) ? QStringLiteral("these were") : QStringLiteral("this was"),
                               changedThings.isEmpty() ? QString() : QStringLiteral(" too"), list(unknownThings));
    }
    paragraphs << QStringLiteral("Put back: everything goes back to how it was before that save, and %1 are lost.")
                      .arg(shown.empty() || !damaged.isEmpty() ? QStringLiteral("changes made since")
                                                               : QStringLiteral("such changes"));
    ctx.setUndoAsk(std::move(ask));
    ctx.setUndoRefusal(SaveContext::UndoRefusal::AskFirst);
    return ChangeOutcome::failure(paragraphs.join(QStringLiteral("\n\n")));
}

std::optional<ChangeOutcome> RestoreBackupsChange::refusalOverNewerWork(SaveContext &ctx, bool librariesOnly) const
{
    if (m_cutOffMode) {
        return refusalOrQuestion(ctx, librariesOnly);
    }
    if (!m_after) {
        return std::nullopt;
    }
    const std::string stickRoot = stickRootOfBackups();
    QStringList changed;
    QStringList cannotTell;
    bool unreadable = false;
    std::vector<std::string> log;
    // Every file the undo would restore, remove or move back, as the
    // records name it. One the save left no fingerprint for refuses as
    // "cannot tell". Analysis files are read whole: cues live in them.
    std::vector<std::string> files = recordFilesOf(m_backups);
    std::erase_if(files, [&](const std::string &file) {
        return untouched(file) || (librariesOnly && !infrastructure::isLibraryFile(file));
    });
    // Whether every changed one was written by another program while the
    // save waited (#514).
    bool duringSave = true;
    QElapsedTimer sinceSaid;
    sinceSaid.start();
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::string &file = files[i];
        if (file.ends_with("-shm")) {
            continue;
        }
        if (ctx.cancel().cancelled()) {
            return cancelledWhileChecking(ctx);
        }
        if (i == 0 || sinceSaid.elapsed() >= 1000) {
            ctx.status(QStringLiteral("Checking that nothing changed on the stick since that save (%1 of %2 files)")
                           .arg(i + 1)
                           .arg(files.size()));
            sinceSaid.restart();
        }
        const auto known = m_after->find(application::normalizedPathKey(file));
        const auto verdict = infrastructure::compareUndoFingerprintWithFile(
            known == m_after->end() ? infrastructure::undoFingerprintUnknown() : known->second, pathFromUtf8(file));
        switch (verdict) {
        case infrastructure::UndoFingerprintVerdict::Same:
            continue;
        case infrastructure::UndoFingerprintVerdict::Changed:
            changed << whatTheFileIs(file, stickRoot);
            log.push_back("changed " + file);
            duringSave = duringSave && known != m_after->end() && known->second.changedDuringSave;
            break;
        case infrastructure::UndoFingerprintVerdict::CannotTell:
            cannotTell << whatTheFileIs(file, stickRoot);
            log.push_back("cannot tell " + file);
            break;
        case infrastructure::UndoFingerprintVerdict::Unreadable:
            unreadable = true;
            log.push_back("unreadable " + file);
            break;
        }
    }
    if (changed.isEmpty() && cannotTell.isEmpty() && !unreadable) {
        return std::nullopt;
    }
    // A stick that went is a pull, whatever its files read as. Asked of
    // the records, on the stick and read a moment ago, rather than of its
    // folder: a mount point that lingers after a pull is still a folder,
    // and every file in it reads as absent.
    bool recordsThere = true;
    for (const UndoableBackup &backup : m_backups) {
        recordsThere = recordsThere
                       && infrastructure::backup::FilesystemBackupStore(backup.backupDir.toStdString())
                              .isRestorable(backup.id.toStdString());
    }
    std::error_code ec;
    // The save's own pull signal too: a cache may still answer for the
    // records a moment after a pull.
    if (!recordsThere || ctx.stickWentAway()
        || (!stickRoot.empty() && !std::filesystem::is_directory(pathFromUtf8(stickRoot), ec))) {
        ctx.log().record("undo: refused, the stick or its backups folder is not there to compare its files");
        ctx.setUndoRefusal(SaveContext::UndoRefusal::StickGone);
        return ChangeOutcome::failure(QStringLiteral(
            "The stick, or its backups folder, is not there, so Undo Last Save could not check it. Nothing was "
            "restored: check that the stick is plugged in and press Undo Last Save again."));
    }
    // Nothing but files that do not read: a damaged one is asked about, as
    // after a cut-off save, since no program that is closed makes it read
    // again (#519). Nor files the save knew another program had changed: the
    // person was told that Undo Last Save takes that program's work with it,
    // and is asked before it does (#514).
    if (cannotTell.isEmpty() && (changed.isEmpty() || duringSave)) {
        return refusalOrQuestion(ctx, librariesOnly);
    }
    std::string joined;
    for (const std::string &line : log) {
        joined += (joined.empty() ? "" : "; ") + line;
    }
    ctx.log().record("undo: refused, the stick is not as the save left it: " + joined);
    const QString on = m_stickName.isEmpty() ? QStringLiteral("the stick") : m_stickName;
    const QString backupHelp = QStringLiteral(
        "If you have a full backup of this stick from before the save, you can restore it in Manage Backups.");
    if (!changed.isEmpty()) {
        ctx.setUndoRefusal(SaveContext::UndoRefusal::NewerWork);
        bool plural = false;
        const QString what = named(changed, &plural);
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save did not restore anything: %1 on %2 %3 changed since that save, and undoing "
                           "would throw that away. Playing from the stick in a player changes its library too. %4")
                .arg(what, on, plural ? QStringLiteral("have") : QStringLiteral("has"), backupHelp));
    }
    ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
    bool plural = false;
    const QString what = named(cannotTell, &plural);
    const QString it = plural ? QStringLiteral("them") : QStringLiteral("it");
    return ChangeOutcome::failure(
        QStringLiteral("Undo Last Save did not restore anything: Seabass cannot tell whether %1 on %2 changed since "
                       "that save, so it puts nothing back over %3. %4")
            .arg(what, on, it, backupHelp));
}

// In what the person said yes to: that the songs stay, for the library that
// does not read. No path key looks like it.
const std::string SongsStayFor = "songs stay for ";

// The first three of these files, each with its folder on the stick, and how
// many more there are.
static QString namesAndFolders(const std::vector<std::string> &files, const std::string &stickRoot)
{
    constexpr std::size_t Named = 3;
    QStringList named;
    for (std::size_t i = 0; i < files.size() && i < Named; ++i) {
        const std::filesystem::path file = pathFromUtf8(files[i]);
        std::filesystem::path folder = file.parent_path();
        if (const auto onStick = folder.lexically_relative(pathFromUtf8(stickRoot)); !stickRoot.empty() && !onStick.empty()
            && *onStick.begin() != "..") {
            folder = onStick;
        }
        named << QStringLiteral("\u201c%1\u201d in %2").arg(QString::fromStdString(pathToUtf8(file.filename())),
                                                           QString::fromStdString(pathToGenericUtf8(folder)));
    }
    QString text = named.join(QStringLiteral(", "));
    if (files.size() > Named) {
        text += QStringLiteral(" and %1 more, every one in the log").arg(files.size() - Named);
    }
    return text;
}

std::filesystem::path libraryDatabaseOf(const std::string &format, const std::string &stickRoot)
{
    if (stickRoot.empty()) {
        return {};
    }
    const std::filesystem::path root = pathFromUtf8(stickRoot);
    if (format == "rekordbox") {
        return root / "PIONEER" / "rekordbox" / "export.pdb";
    }
    if (format == "onelibrary") {
        return root / "PIONEER" / "rekordbox" / "exportLibrary.db";
    }
    return format == "engine" ? infrastructure::engine::engineMainDatabasePath(root) : std::filesystem::path();
}

std::optional<application::LibraryNamingPlace::Database> databaseAsItIs(const std::filesystem::path &database)
{
    std::error_code sizeEc;
    std::error_code timeEc;
    const std::filesystem::path file = infrastructure::longPathSafe(database);
    const std::uintmax_t size = std::filesystem::file_size(file, sizeEc);
    const auto modified = std::filesystem::last_write_time(file, timeEc);
    if (database.empty() || sizeEc || timeEc) {
        return std::nullopt;
    }
    return application::LibraryNamingPlace::Database{size, infrastructure::stick_backup::toUnixSeconds(modified)};
}

// Whether the database was written between the two. A time that is whole
// quarter hours off is FAT's in another time zone, and one up to two seconds
// off is the same as the stick rounds it. Unread, it is not said to be.
static bool writtenSince(const std::optional<application::LibraryNamingPlace::Database> &before,
                         const std::optional<application::LibraryNamingPlace::Database> &now)
{
    if (!before || !now) {
        return false;
    }
    if (before->size != now->size) {
        return true;
    }
    constexpr std::int64_t Quarter = 15 * 60;
    const std::int64_t apart = std::max(before->modifiedUnix, now->modifiedUnix) - std::min(before->modifiedUnix, now->modifiedUnix);
    const std::int64_t off = apart % Quarter;
    return std::min(off, Quarter - off) > 2;
}

std::map<std::string, RestoreBackupsChange::SongTaken> RestoreBackupsChange::songsTakenAway(std::size_t *unknown, bool *noteUnread) const
{
    const auto isSongThere = [](const std::string &file) {
        return infrastructure::undoComparesByEnds(pathFromUtf8(file), std::numeric_limits<std::uintmax_t>::max())
            && !infrastructure::lookAt(infrastructure::longPathSafe(pathFromUtf8(file))).notThere();
    };
    std::map<std::string, SongTaken> songs;
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != backup.id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.absentPaths) {
                if (isSongThere(file)) {
                    songs.insert_or_assign(application::normalizedPathKey(file), SongTaken{file, false, {}});
                }
            }
            for (const auto &[from, to] : record.movedPaths) {
                const std::string key = application::normalizedPathKey(to);
                if (!isSongThere(to) || songs.contains(key)) {
                    continue;
                }
                const auto named = record.namedBeforeMove.find(to);
                if (named == record.namedBeforeMove.end()) {
                    if (unknown) {
                        ++*unknown;
                    }
                    continue;
                }
                if (noteUnread) {
                    *noteUnread = *noteUnread || record.namedBeforeUnread;
                }
                SongTaken song{to, true, {}};
                for (const application::LibraryNamingPlace &library : named->second) {
                    song.namedBefore.insert_or_assign(library.library, library);
                }
                songs.emplace(key, std::move(song));
            }
        }
    }
    return songs;
}

bool RestoreBackupsChange::untouched(const std::string &file) const
{
    return !m_untouched.empty() && m_untouched.contains(application::normalizedPathKey(file));
}

void RestoreBackupsChange::leaveSongs(const std::vector<std::string> &databases)
{
    m_left.clear();
    m_untouched.clear();
    m_songsLeft.clear();
    m_movedLeft.clear();
    if (databases.empty()) {
        return;
    }
    std::set<std::string> formats;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        const std::string name = pathToUtf8(libraryDatabaseOf(format, "/").filename());
        if (std::any_of(databases.begin(), databases.end(),
                        [&](const std::string &database) { return pathToUtf8(pathFromUtf8(database).filename()) == name; })) {
            formats.insert(format);
        }
    }
    for (const auto &[key, song] : songsTakenAway()) {
        if (std::any_of(formats.begin(), formats.end(), [&](const std::string &format) { return song.takenFrom(format); })) {
            m_left.insert(key);
            (song.moved ? m_movedLeft : m_songsLeft).push_back(song.file);
        }
    }
    // PIONEER for rekordbox and OneLibrary, Engine Library for Engine: their
    // databases are two folders down.
    std::vector<std::string> folders;
    for (const std::string &database : databases) {
        folders.push_back(application::normalizedPathKey(pathToUtf8(pathFromUtf8(database).parent_path().parent_path())));
    }
    std::set<std::string> putBack;
    // Where a file goes back to that the save moved aside: what is there now
    // has to go, or the move back finds its place taken.
    std::set<std::string> movedBackTo;
    std::set<std::string> movedFrom;  // the other place of a moved song that stays
    std::set<std::string> beside;
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != backup.id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.filePaths) {
                putBack.insert(application::normalizedPathKey(file));
            }
            for (const auto &[from, to] : record.movedPaths) {
                movedBackTo.insert(application::normalizedPathKey(from));
                if (m_left.contains(application::normalizedPathKey(to))) {
                    movedFrom.insert(application::normalizedPathKey(from));
                }
            }
            for (const std::string &file : record.absentPaths) {
                const std::string key = application::normalizedPathKey(file);
                if ((infrastructure::isAnalysisFilePath(file) || key.find("/artwork/") != std::string::npos)
                    && std::any_of(folders.begin(), folders.end(), [&](const std::string &folder) {
                           return key.starts_with(folder + "/");  // path-ok: a file's place under a folder of the stick
                       })) {
                    beside.insert(key);
                }
            }
        }
    }
    // Made for a song that save copied: one it only moved has none of it.
    for (const std::string &key : beside) {
        if (!m_songsLeft.empty() && !movedBackTo.contains(key)) {
            m_left.insert(key);
        }
    }
    // Written again by a later part of that save: that is taken back, so it
    // is compared like any other.
    m_untouched = m_left;
    m_untouched.insert(movedFrom.begin(), movedFrom.end());
    for (const std::string &key : putBack) {
        m_untouched.erase(key);
    }
}

std::optional<ChangeOutcome> RestoreBackupsChange::refusalOverOtherLibraries(SaveContext &ctx, LibrariesRead &read)
{
    namespace fs = std::filesystem;
    m_unread.clear();
    std::size_t unknown = 0;
    bool noteUnread = false;
    const std::map<std::string, SongTaken> songs = songsTakenAway(&unknown, &noteUnread);
    if (noteUnread) {
        ctx.log().record("undo: the note of which libraries named the moved songs' places before cannot be read, so every "
                         "library that lists one counts as newer");
    }
    if (unknown > 0 && !m_saidUnknown) {
        m_saidUnknown = true;
        ctx.log().record("undo: moves " + std::to_string(unknown) + " song(s) back without a look at the other libraries, the "
                         "backup is from a Seabass that did not note which of them named the place");
    }
    if (songs.empty()) {
        return std::nullopt;
    }
    // What the records name goes back to how it was.
    std::set<std::string> inRecords;
    for (const std::string &file : filesNamedBy(m_backups, false)) {
        inRecords.insert(application::normalizedPathKey(file));
    }

    // Every library there now: of the save's own folders, of those beside
    // them, and of the stick the backups are for. The session may not have
    // heard of one made since.
    const std::string stickRoot = stickRootOfBackups();
    std::set<std::string> roots;
    for (const std::string &root : {stickRoot, ctx.stickRoot()}) {
        if (!root.empty()) {
            roots.insert(infrastructure::paths::normalStickRoot(root));
        }
    }
    enum class Format { Rekordbox, OneLibrary, Engine };
    struct Library
    {
        Format format;
        std::string formatName;  // as a Track has it
        std::string folder;  // what its reader takes
        fs::path database;
        QString name;
    };
    std::vector<Library> libraries;
    for (const std::string &each : roots) {
        const fs::path root = pathFromUtf8(each);
        const fs::path pioneer = root / "PIONEER";
        const fs::path engine = infrastructure::engine::engineLibraryPath(root);
        libraries.push_back({Format::Rekordbox, "rekordbox", pathToUtf8(pioneer), libraryDatabaseOf("rekordbox", each),
                             QStringLiteral("the rekordbox library")});
        libraries.push_back({Format::OneLibrary, "onelibrary", pathToUtf8(pioneer), libraryDatabaseOf("onelibrary", each),
                             QStringLiteral("OneLibrary")});
        libraries.push_back({Format::Engine, "engine", pathToUtf8(engine), libraryDatabaseOf("engine", each),
                             QStringLiteral("the Engine library")});
    }

    const QString on = m_stickName.isEmpty() ? QStringLiteral("the stick") : m_stickName;
    // Told at the end: another library may list a song, which no yes helps.
    std::vector<const Library *> unread;
    std::map<std::string, SongTaken> maybeUsed;  // in one of those
    const auto cannotTell = [&](const Library &library, const std::map<std::string, SongTaken> &from, const std::string &why) {
        ctx.log().record("undo: " + pathToUtf8(library.database) + " was not part of that save and cannot be read: " + why);
        // It named their places before the save already: nothing to ask.
        if (!from.empty()) {
            unread.push_back(&library);
            maybeUsed.insert(from.begin(), from.end());
        }
    };
    for (const Library &library : libraries) {
        if (inRecords.count(application::normalizedPathKey(pathToUtf8(library.database))) != 0) {
            continue;  // goes back to how it was, and was compared
        }
        if (ctx.cancel().cancelled()) {
            return cancelledWhileChecking(ctx, m_keepWrittenTimes);
        }
        const std::string database = pathToUtf8(library.database);
        const infrastructure::Looked there = infrastructure::lookAt(library.database);
        std::map<std::string, SongTaken> from;  // it is to keep these
        std::set<std::string> namedBefore;      // and named the place of these, and was written since
        const auto asItIs = databaseAsItIs(library.database);
        for (const auto &[key, song] : songs) {
            if (song.takenFrom(library.formatName)) {
                from.emplace(key, song);
            } else if (writtenSince(song.namedBefore.at(library.formatName).database, asItIs)) {
                namedBefore.insert(key);
            }
        }
        if (from.empty() && namedBefore.empty()) {
            m_namedAgain.erase(database);
            continue;
        }
        if (there.notThere()) {
            m_namedAgain.erase(database);
            // Engine 1.x keeps its database elsewhere, and Seabass reads none
            // of those: said in the log, once, and nothing more. The person
            // can't do anything about it.
            const fs::path root = pathFromUtf8(library.folder).parent_path();
            if (library.format == Format::Engine && infrastructure::engine::hasOnlyEngine1x(root)
                && read.emplace(library.folder, infrastructure::StickDatabaseStamp{}).second) {
                ctx.log().record("undo: the Engine 1.x library in " + library.folder
                                 + " was not looked into for the song(s) this removes, Seabass does not read that version");
            }
            continue;
        }
        if (!there.isFile()) {
            cannotTell(library, from, there.cannotTell() ? there.error.message() : "it is no file");
            continue;
        }
        // Before the read: a write during it is seen the next time.
        const auto known = read.find(database);
        const infrastructure::StickDatabaseStamp stamp =
            infrastructure::stampCatalog(library.database, known == read.end() ? nullptr : &known->second);
        if (known != read.end() && known->second == stamp) {
            continue;
        }
        ctx.status(QStringLiteral("Checking which songs %1 uses").arg(library.name));
        std::vector<domain::Track> tracks;
        std::string doesNotRead;
        try {
            if (library.format == Format::Rekordbox) {
                infrastructure::rekordbox::KaitaiRekordboxReader reader(library.folder);
                reader.setCancellationToken(ctx.cancel());
                // Its playlists do not matter here, a missing track does.
                reader.setTolerateDamagedEntries(true);
                tracks = reader.readTracks();
                if (reader.damage().tracksMissing()) {
                    doesNotRead = "some of its track entries are damaged";
                }
            } else if (library.format == Format::OneLibrary) {
                infrastructure::onelibrary::OneLibraryReader reader(library.folder);
                reader.setCancellationToken(ctx.cancel());
                tracks = reader.readTracks();
            } else {
                infrastructure::engine::LibdjinteropEngineReader reader(library.folder);
                reader.setCancellationToken(ctx.cancel());
                // No song is opened for where its cues are: only its place is asked for.
                reader.setCorrectMp3CueTiming(false);
                tracks = reader.readTracks();
            }
        } catch (const application::OperationCancelled &) {
            return cancelledWhileChecking(ctx, m_keepWrittenTimes);
        } catch (const std::exception &e) {
            doesNotRead = e.what();
        }
        std::set<std::string> listed;
        std::set<std::string> listedMoved;
        NamedAgain again{library.name, {}};
        for (const domain::Track &track : tracks) {
            if (track.pathUnread) {
                doesNotRead = "the place of one of its songs does not read";
            } else if (track.streamingSource.empty() && !track.filePath.empty()) {
                const std::string key = application::normalizedPathKey(track.filePath);
                if (const auto song = from.find(key); song != from.end()) {
                    (song->second.moved ? listedMoved : listed).insert(song->second.file);
                } else if (namedBefore.contains(key)) {
                    again.songs.insert(songs.at(key).file);
                }
            }
        }
        if (!listed.empty() || !listedMoved.empty()) {
            ctx.log().record("undo: refused, " + database + " was not part of that save and lists "
                             + std::to_string(listed.size()) + " song(s) it would remove and "
                             + std::to_string(listedMoved.size()) + " it would move away, "
                             + (listed.empty() ? *listedMoved.begin() : *listed.begin()) + " first");
            ctx.setUndoRefusal(SaveContext::UndoRefusal::OtherLibrary);
            const bool one = listed.size() + listedMoved.size() == 1;
            const auto these = [](const std::set<std::string> &files) {
                const QString first = QString::fromStdString(pathToUtf8(pathFromUtf8(*files.begin()).filename()));
                return files.size() == 1 ? QStringLiteral("\u201c%1\u201d").arg(first)
                                         : QStringLiteral("%1 songs, \u201c%2\u201d for one,").arg(QString::number(files.size()), first);
            };
            QStringList would;
            if (!listed.empty()) {
                would << QStringLiteral("remove %1 from %2").arg(these(listed), on);
            }
            if (!listedMoved.empty()) {
                would << (listedMoved.size() == 1 ? QStringLiteral("move %1 away from its place on %2")
                                                  : QStringLiteral("move %1 away from their places on %2")).arg(these(listedMoved), on);
            }
            const QString what = would.join(QStringLiteral(" and "));
            if (m_keepWrittenTimes) {
                return ChangeOutcome::failure(
                    QStringLiteral("it would first %1, and %2 there uses %3 too. That library was not part of "
                                   "that save, so it could be left without %4. Nothing was changed. ")
                        .arg(what, library.name, one ? QStringLiteral("it") : QStringLiteral("them"),
                             one ? QStringLiteral("its file") : QStringLiteral("their files"))
                    + (!listedMoved.empty() && noteUnread
                           ? QStringLiteral("Seabass could not read its note of which libraries knew that place before the save, so "
                                            "this may be one of them. Close any other program that uses the stick, then press Carry "
                                            "On again. If that does not help, discard your changes: the stick then stays as it is now")
                           : QStringLiteral("To keep the stick as it is now, discard your changes")));
            }
            QString next;
            if (!listed.empty()) {
                next += QStringLiteral(" To take %1 off the stick everywhere, choose Delete from Stick in Browse.")
                            .arg(one ? QStringLiteral("it") : listedMoved.empty() ? QStringLiteral("them")
                                 : listed.size() == 1 ? QStringLiteral("the first") : QStringLiteral("the first ones"));
            }
            if (!listedMoved.empty() && noteUnread) {
                next += QStringLiteral(" Seabass could not read its note of which libraries knew that place before the save, so "
                                       "this may be one of them. Close any other program that uses the stick, then press Undo "
                                       "Last Save again.");
            }
            if (!listedMoved.empty()) {
                next += QStringLiteral(" To have %1 in the old folder all the same, move %1 there with a file manager. Moved "
                                       "files in Library Health can then point the libraries at the new place.")
                            .arg(one ? QStringLiteral("it") : listed.empty() ? QStringLiteral("them")
                                 : listedMoved.size() == 1 ? QStringLiteral("the moved one") : QStringLiteral("the moved ones"));
            }
            return ChangeOutcome::failure(
                QStringLiteral("Undo Last Save did not restore anything: it would %1, and %2 there uses %3 "
                               "too. That library was not part of that save, so it would be left without %4.")
                    .arg(what, library.name, one ? QStringLiteral("it") : QStringLiteral("them"),
                         one ? QStringLiteral("its file") : QStringLiteral("their files"))
                + next);
        }
        if (!doesNotRead.empty()) {
            cannotTell(library, from, doesNotRead);
            continue;
        }
        m_namedAgain.insert_or_assign(database, std::move(again));
        read.insert_or_assign(database, stamp);
    }
    if (unread.empty()) {
        return std::nullopt;
    }
    // A stick that went reads as nothing.
    if (auto pull = refusalForAPull(ctx, stickRoot)) {
        return pull;
    }
    QStringList names;
    std::vector<std::string> databases;
    bool allAllowed = true;
    for (const Library *library : unread) {
        if (!names.contains(library->name)) {
            names << library->name;
        }
        databases.push_back(pathToUtf8(library->database));
        allAllowed = allAllowed && m_allowedOver.contains(SongsStayFor + databases.back());
    }
    m_unread = databases;
    const QString last = names.takeLast();
    const QString what = names.isEmpty() ? last : QStringLiteral("%1 and %2").arg(names.join(QStringLiteral(", ")), last);
    const auto moved = std::count_if(maybeUsed.begin(), maybeUsed.end(), [](const auto &song) { return song.second.moved; });
    const bool one = maybeUsed.size() == 1;
    const QString it = one ? QStringLiteral("it") : QStringLiteral("them");
    // "song that save copied"
    const QString copied = (one ? QStringLiteral("song") : QStringLiteral("%1 songs").arg(maybeUsed.size()))
        + QStringLiteral(" that save ")
        + (moved == 0 ? QStringLiteral("copied")
                      : std::size_t(moved) == maybeUsed.size() ? QStringLiteral("moved") : QStringLiteral("copied or moved"));
    if (m_keepWrittenTimes) {
        ctx.setUndoRefusal(SaveContext::UndoRefusal::OtherLibrary);
        return ChangeOutcome::failure(
            QStringLiteral("it would first %1 the %2, and could not read %3 on %4 to see whether %5 used "
                           "there. Nothing was changed. Close any other program that uses the stick, then press Carry On again. If "
                           "that does not help, discard your changes: the stick then stays as it is now")
                .arg(moved == 0 ? QStringLiteral("remove") : QStringLiteral("take back"), copied, what, on, one ? QStringLiteral("it is") : QStringLiteral("they are")));
    }
    if (allAllowed) {
        ctx.log().record("undo: leaves " + std::to_string(maybeUsed.size()) + " song(s) on the stick, as the person said");
        return std::nullopt;
    }
    // Asked together with what else there is to ask, which is then not about
    // the songs. Work done since that no yes covers refuses, as ever.
    leaveSongs(databases);
    ctx.setUndoRefusal(SaveContext::UndoRefusal::None);
    UndoAsked ask = m_allowedOver;
    QString question;
    if (auto other = refusalOverNewerWork(ctx)) {
        if (ctx.undoRefusal() != SaveContext::UndoRefusal::AskFirst) {
            return other;
        }
        ask = ctx.undoAsk();
        question = other->error + QStringLiteral("\n\n");
    }
    for (const std::string &database : databases) {
        ask.emplace(SongsStayFor + database, UndoAskedFile{});
    }
    question += QStringLiteral("Seabass can't read %1, so it can't see whether the %2 %3 used there. With Put back, "
                               "%4 and everything else goes back to how it was before that save. To take %5 back too, "
                               "choose Leave as it is, close any other program that uses the stick, then press Undo Last Save again.")
                    .arg(what, copied, one ? QStringLiteral("is") : QStringLiteral("are"),
                         moved == 0 ? (one ? QStringLiteral("the song stays on the stick") : QStringLiteral("the songs stay on the stick"))
                                    : (one ? QStringLiteral("the song stays where it is") : QStringLiteral("the songs stay where they are")),
                         it);
    ctx.log().record("undo: asks whether " + std::to_string(maybeUsed.size()) + " song(s) may stay, for a library that does not read");
    ctx.setUndoAsk(std::move(ask));
    ctx.setUndoRefusal(SaveContext::UndoRefusal::AskFirst);
    return ChangeOutcome::failure(question);
}

void RestoreBackupsChange::leaveOutWhatIsGone(SaveContext &ctx, const std::set<std::string> &restoredFiles,
                                              const std::string &pendingPath, const std::string &stickRoot)
{
    namespace fs = std::filesystem;
    int leftOut = 0;
#ifndef _WIN32
    // Whether `path` begins with `root` byte for byte, then a separator.
    const auto spelledUnder = [](const std::string &path, std::string root) {
        while (root.size() > 1 && root.back() == '/') {
            root.pop_back();
        }
        return path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/';  // path-ok: a file's place under the stick's root
    };
#endif
    std::set<std::string> restoredKeys;
    for (const std::string &file : restoredFiles) {
        restoredKeys.insert(application::normalizedPathKey(file));
    }
    // The list of files waiting to be deleted, as a record put it back:
    // an entry whose file is gone (deleted by the save being undone, which
    // nothing can bring back) is left out. Only entries on this stick, by
    // whole path components (isUnderStickRoot): one naming another place,
    // a second stick of the same name mounted at "<root>1" among them, is
    // not this stick's to judge. And only a file certainly gone: one the
    // filesystem cannot answer for (an error, a refusal, a name too long)
    // stays listed.
    if (!pendingPath.empty() && !stickRoot.empty() && restoredKeys.contains(application::normalizedPathKey(pendingPath))) {
        infrastructure::cleanup::PendingDeletionManifest manifest(pendingPath, stickRoot);
        std::vector<infrastructure::cleanup::PendingDeletion> entries;
        if (manifest.readAll(entries)) {
            std::set<std::string> gone;
            infrastructure::paths::FolderNames folders;
            for (const auto &entry : entries) {
                if (!infrastructure::cleanup::isUnderStickRoot(entry.filePath, stickRoot)) {
                    continue;
                }
#ifndef _WIN32
                // isUnderStickRoot folds case, the filesystem here does
                // not: an entry stored while the stick's label was spelt
                // "dj" reads as absent under "DJ". Not certainly gone, so
                // it stays listed.
                if (!spelledUnder(entry.filePath, stickRoot)) {
                    continue;
                }
#endif
                // Nor is one whose accented letter the stick writes another
                // way: the save cleared the entry and left the file (#501).
                if (infrastructure::paths::isItGone(entry.filePath, stickRoot, folders).answer
                    == infrastructure::paths::IsItGone::Answer::Gone) {
                    gone.insert(entry.filePath);
                }
            }
            if (!gone.empty()) {
                if (manifest.removeProcessed(gone)) {
                    leftOut += static_cast<int>(gone.size());
                    for (const std::string &file : gone) {
                        ctx.log().record("undo: left out of the list of files waiting to be deleted, the file is "
                                         "already removed -> " + file);
                    }
                } else {
                    ctx.log().record("undo: the list of files waiting to be deleted names files already removed, and "
                                     "could not be rewritten without them");
                }
            }
        }
    }
    // The records of kept analyses, as the records put them back: one
    // whose kept analysis is gone (removed by the save being undone) is
    // left out, as an entry is never left with no analysis to describe.
    // Each was protected above, so a rollback of this undo puts it back.
    if (!stickRoot.empty()) {
        const std::string keptDirKey = application::normalizedPathKey(
            pathToUtf8(infrastructure::paths::stickKeptRekordboxAnalysisDir(pathFromUtf8(stickRoot))));
        std::set<std::string> touched;
        for (const std::string &file : restoredFiles) {
            const fs::path record = pathFromUtf8(file);
            const fs::path entry = infrastructure::local::keptRekordboxEntryFileBeside(record);
            if (entry.empty() || application::normalizedPathKey(pathToUtf8(record.parent_path())) != keptDirKey) {
                continue;
            }
            // Only when the analysis is certainly gone and the record there.
            std::error_code ec;
            if (infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(entry), ec) || ec) {
                continue;
            }
            if (!infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(record), ec) || ec) {
                continue;
            }
            std::string failure;
            if (infrastructure::removeEntry(record, failure)) {
                ++leftOut;
                touched.insert(file);
                ctx.log().record("undo: left out the record of a kept analysis that is already removed -> " + file);
            } else {
                ctx.log().record("undo: could not leave out the record of a kept analysis that is already removed -> "
                                 + file + " (" + failure + ")");
            }
        }
        if (!touched.empty()) {
            noteKeptAnalysisFilesChanged(pathFromUtf8(stickRoot), touched);
        }
    }
    if (leftOut > 0) {
        ctx.addSummaryNote(leftOut == 1 ? QStringLiteral("1 entry for a file already removed was left out.")
                                        : QStringLiteral("%1 entries for files already removed were left out.").arg(leftOut));
    }
}

QString RestoreBackupsChange::description() const
{
    return QStringLiteral("Undo the last save (%1 backup(s))").arg(m_backups.size());
}

std::vector<std::string> RestoreBackupsChange::otherFilesReplaced() const
{
    std::vector<std::string> files;
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id == backup.id.toStdString()) {
                files.insert(files.end(), record.filePaths.begin(), record.filePaths.end());
            }
        }
    }
    return files;
}

// Before the first file is put back: the undo's own note is not on the
// stick, and no other names its backups (#591).
ChangeOutcome RestoreBackupsChange::refusalWithoutNote(SaveContext &ctx) const
{
    if (!m_keepWrittenTimes) {
        if (auto pull = refusalForAPull(ctx, ctx.stickRoot())) {
            return std::move(*pull);
        }
    }
    const bool full = ctx.noteFoundStickFull();
    ctx.setUndoRefusal(full ? SaveContext::UndoRefusal::StickFull : SaveContext::UndoRefusal::CannotCheck);
    ctx.log().record("undo: stopped before it wrote anything, its note could not be written");
    const QString why = QStringLiteral("the note Seabass needs to finish it, should it be cut off, could not be written to the "
                                       "stick%1. Nothing was changed.")
                            .arg(full ? QStringLiteral(", which is full") : QString());
    if (m_keepWrittenTimes) {
        return ChangeOutcome::failure(why);
    }
    return ChangeOutcome::failure(QStringLiteral("Undo Last Save stopped: ") + why
                                  + (full ? QStringLiteral(" Make room on the stick, then press Undo Last Save again.")
                                          : QStringLiteral(" Check that the stick can be written to, then press Undo Last Save again.")));
}

std::optional<ChangeOutcome> RestoreBackupsChange::refusalOverNote(SaveContext &ctx)
{
    using infrastructure::backup::NoteNames;
    const std::string root = ctx.stickRoot();
    // Without a stick no save leaves a note.
    if (!m_lookAtNote || root.empty()) {
        return std::nullopt;
    }
    std::set<std::string> ours;
    for (const UndoableBackup &backup : m_backups) {
        ours.insert(backup.id.toStdString());
    }
    m_note = infrastructure::backup::whatTheNoteNames(infrastructure::backup::backupDirForStickRoot(root), ours);
    if (m_note == NoteNames::Ours) {
        return std::nullopt;
    }
    // On a stick pulled just now the note reads as gone too: looked at after
    // it, as the stick may go in between.
    if (auto pull = refusalForAPull(ctx, root)) {
        return pull;
    }
    const QString on = m_stickName.isEmpty() ? QStringLiteral("the stick") : m_stickName;
    if (m_note == NoteNames::NotReadable) {
        ctx.log().record("undo: refused, the note of the save to be undone cannot be read");
        ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save did not restore anything: Seabass could not read its note of that save on %1, so it "
                           "cannot tell whether something was saved there since. Take the stick out, plug it in again and press "
                           "Undo Last Save again. If this comes back, check the stick for errors.")
                .arg(on));
    }
    if (m_note == NoteNames::Another) {
        ctx.log().record("undo: refused, the stick's note names another save by now");
        ctx.setUndoRefusal(SaveContext::UndoRefusal::NewerWork);
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save did not restore anything: something else was saved on %1 since that save, and undoing "
                           "it now would throw that away. The stick stays as it is, and this undo is not offered any more. The "
                           "newer save did not finish either: open the stick again to undo that one, which goes back to the "
                           "stick as it was before it, perhaps still with a part of this save. If you have a full backup of "
                           "this stick from before both, you can restore it in Manage Backups.")
                .arg(on));
    }
    ctx.log().record(m_note == NoteNames::Gone ? "undo: the note of the save to be undone is gone, the files decide"
                                               : "undo: the note of the save to be undone is damaged, the files decide");
    return std::nullopt;
}

void RestoreBackupsChange::beforeSave(SaveContext &ctx)
{
    ctx.noteRekordboxBaselineRecordedBySave();
    bool before = false;
    const std::string stickRoot = ctx.stickRoot();
    if (!stickRoot.empty() && infrastructure::local::savedSinceRecordInStep(pathFromUtf8(stickRoot), &before)) {
        before = false;
    }
    ctx.onAfterCommit([&ctx, before](const SaveContext::AfterCommit &) { noteRecordAfterUndo(ctx, before); });
}

namespace
{
std::function<void()> &beforeRecordsCheckForTesting()
{
    static std::function<void()> hook;
    return hook;
}
}  // namespace

void RestoreBackupsChange::setBeforeRecordsCheckForTesting(std::function<void()> hook)
{
    beforeRecordsCheckForTesting() = std::move(hook);
}

ChangeOutcome RestoreBackupsChange::apply(SaveContext &ctx)
{
    if (m_keepWrittenTimes) {
        ctx.keepWrittenTimes();
    }
    if (const auto &hook = beforeRecordsCheckForTesting()) {
        hook();
    }
    // Every record there, and each the very one the save made: a record
    // that went (released to free room, pruned, deleted by Free Up Space)
    // may have left its name to a later one, which is not this save's way
    // back. Known by the identity written into it; a record made before
    // 1.1 has none, and is taken by its name as before.
    QStringList missing;
    QStringList replaced;
    QStringList unrecognised;
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        if (!store.isRestorable(backup.id.toStdString())) {
            missing << backup.id;
        } else if (!backup.identity.isEmpty()) {
            // An identity that is not there or does not read says nothing
            // about another record: only that this one is not known.
            const std::string now = store.identityOf(backup.id.toStdString());
            if (now.empty()) {
                unrecognised << backup.id;
            } else if (now != backup.identity.toStdString()) {
                replaced << backup.id;
            }
        }
    }
    // Not there because the stick, or its backups folder, is not there: a
    // pull, not a record gone. Looked at after the records, as the stick
    // may go in between.
    if (!missing.isEmpty()) {
        bool folderGone = false;
        for (const UndoableBackup &backup : m_backups) {
            std::error_code ec;
            folderGone = folderGone || !std::filesystem::is_directory(pathFromUtf8(backup.backupDir.toStdString()), ec)
                         || (!backup.stickRoot.isEmpty() && !std::filesystem::is_directory(pathFromUtf8(backup.stickRoot.toStdString()), ec));
        }
        if (folderGone) {
            ctx.log().record("undo: refused, the stick or its backups folder is not there");
            ctx.setUndoRefusal(SaveContext::UndoRefusal::StickGone);
            return ChangeOutcome::failure(QStringLiteral(
                "The stick, or its backups folder, is not there, so Undo Last Save could not read its backups. "
                "Nothing was restored: check that the stick is plugged in and press Undo Last Save again."));
        }
    }
    if (!missing.isEmpty() || !replaced.isEmpty() || !unrecognised.isEmpty()) {
        ctx.setUndoRefusal(SaveContext::UndoRefusal::RecordsGone);
        const QStringList gone = missing + replaced + unrecognised;
        ctx.log().record("undo: refused, " + std::to_string(gone.size()) + " of " + std::to_string(m_backups.size())
                         + " backup(s) are not as the save made them"
                         + (missing.isEmpty() ? std::string() : "; gone: " + missing.join(QStringLiteral(", ")).toStdString())
                         + (replaced.isEmpty() ? std::string()
                                               : "; another backup now has the name of "
                                                     + replaced.join(QStringLiteral(", ")).toStdString())
                         + (unrecognised.isEmpty() ? std::string()
                                                   : "; no identity to recognise: "
                                                         + unrecognised.join(QStringLiteral(", ")).toStdString()));
        QStringList reasons;
        if (!replaced.isEmpty()) {
            reasons << QStringLiteral("another backup was made under the same name since");
        }
        if (!unrecognised.isEmpty()) {
            const bool all = unrecognised.size() == gone.size();
            const bool one = unrecognised.size() == 1;
            reasons << QStringLiteral("Seabass cannot recognise %1 as the backup%2 that save made")
                           .arg(all ? (one ? QStringLiteral("it") : QStringLiteral("them"))
                                    : unrecognised.join(QStringLiteral(", ")))
                           .arg(one ? QString() : QStringLiteral("s"));
        }
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save needs %1 of its %2 backup(s), and they are no longer on the stick as the "
                           "last save made them (%3)%4. Nothing was restored, and the stick stays as it is now. If you "
                           "have a full backup of this stick from before the save, you can restore it in Manage "
                           "Backups. The offer to undo goes once your next save has finished.")
                .arg(gone.size())
                .arg(m_backups.size())
                .arg(gone.join(QStringLiteral(", ")))
                .arg(reasons.isEmpty() ? QString() : QStringLiteral(": ") + reasons.join(QStringLiteral(", and "))));
    }

    // Something saved over it in another Seabass (#600).
    if (auto refusal = refusalOverNote(ctx)) {
        return std::move(*refusal);
    }

    // The songs, covers and analysis files as they are before they are
    // compared, for the question right before each is replaced or removed:
    // with many files that is minutes later (#585). A -shm holds nothing.
    std::map<std::string, std::filesystem::file_time_type> timeTells;
    for (const auto &[key, state] : m_allowedOver) {
        if (state.timeAhead) {
            timeTells.emplace(key, state.modified);
        }
    }
    infrastructure::LibraryWatch libraries([folder = m_backups.front().backupDir.toStdString()] {
        std::error_code ec;
        return !std::filesystem::exists(pathFromUtf8(folder), ec);
    }, timeTells);
    QElapsedTimer sinceSaid;
    sinceSaid.start();
    for (const std::string &file : filesNamedBy(m_backups, false)) {
        if (ctx.cancel().cancelled()) {
            return cancelledWhileChecking(ctx, m_keepWrittenTimes);
        }
        if (sinceSaid.elapsed() >= 1000) {
            ctx.status(QStringLiteral("Checking that nothing changed on the stick since that save"));
            sinceSaid.restart();
        }
        if (!infrastructure::isLibraryFile(file) && !file.ends_with("-shm")) {
            libraries.look(file);
        }
    }

    // The person said that the songs stay: they are then neither compared,
    // copied aside nor removed.
    std::vector<std::string> songsStayFor;
    for (const auto &[key, state] : m_allowedOver) {
        if (key.starts_with(SongsStayFor)) {
            songsStayFor.push_back(key.substr(SongsStayFor.size()));
        }
    }
    if (!songsStayFor.empty()) {
        leaveSongs(songsStayFor);
    }

    // Nothing put back over work written on the stick since the save
    // (#413): compared here, under this save's lock, and restored right
    // after without letting go of it.
    auto newerWork = refusalOverNewerWork(ctx);
    // Before a question is asked: a yes to it would not help. Carry On's
    // put-back too: its save copies the songs again, but can stop before that.
    LibrariesRead otherLibraries;
    if (!newerWork || ctx.undoRefusal() == SaveContext::UndoRefusal::AskFirst) {
        if (auto refusal = refusalOverOtherLibraries(ctx, otherLibraries)) {
            return std::move(*refusal);
        }
        // One that did not read when the person was asked reads now, and does
        // not list the songs: nothing is left on its account. With none left
        // that doesn't read, the songs go as in any undo, and so are compared
        // like the rest.
        std::sort(m_unread.begin(), m_unread.end());
        std::sort(songsStayFor.begin(), songsStayFor.end());
        if (m_unread != songsStayFor) {
            ctx.log().record("undo: " + std::to_string(songsStayFor.size() - m_unread.size())
                             + " of the libraries the songs were to stay for can be read now and list none of them");
            // That yes is used up: if one can't be read again at a later look,
            // it may list the songs by then, and they are no longer left.
            for (const std::string &database : songsStayFor) {
                if (!std::binary_search(m_unread.begin(), m_unread.end(), database)) {
                    m_allowedOver.erase(SongsStayFor + database);
                }
            }
            leaveSongs(m_unread);
            ctx.setUndoRefusal(SaveContext::UndoRefusal::None);
            newerWork = refusalOverNewerWork(ctx);
        }
    }
    if (newerWork) {
        return std::move(*newerWork);
    }

    // Without fingerprints nothing is compared: Carry On's put-back, whose
    // session did so right before. A library that doesn't read is then neither
    // asked about, so what it is from here on is what may be replaced (#517).
    ctx.noteEveryWriteIsTold();
    std::map<std::string, infrastructure::StickDatabaseStamp::File> asCompared;
    if (!m_cutOffMode && !m_after) {
        for (const std::string &file : recordFilesOf(m_backups)) {
            if (!infrastructure::isLibraryFile(file)) {
                continue;
            }
            // A log beside it need not be in the record, and may not read.
            for (const std::string &one : {file, file + "-wal", file + "-journal"}) {
                asCompared.emplace(one, infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(one), 100));
            }
        }
    }

    // Everything the restores are about to overwrite, so a failure part-way
    // is rolled back rather than left half undone.
    std::set<std::string> analysisFilesCovered;
    // Every file the records put back, for leaveOutWhatIsGone() below.
    std::set<std::string> restoredFiles;
    // Damaged on the stick, so there is no copy of them: the undo replaces
    // them all the same, and names them (#295).
    std::set<std::string> uncopied;
    const auto copiesBefore = ctx.copiesSoFar();
    // Refused with nothing written: what differs from its copy by now is
    // another program's work, and no rollback puts the copy over it.
    const auto refuse = [&](ChangeOutcome refusal) {
        ctx.forgetCopiesSince(copiesBefore);
        return refusal;
    };
    const auto protect = [&](const std::string &file) {
        const std::vector<std::string> damaged = ctx.protectForUndo(file);
        uncopied.insert(damaged.begin(), damaged.end());
    };
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != backup.id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.filePaths) {
                protect(file);
                restoredFiles.insert(file);
                if (infrastructure::isAnalysisFilePath(file)) {
                    analysisFilesCovered.insert(file);
                }
            }
            // Files the save created, which the restore removes: a
            // rollback has to bring them back too.
            for (const std::string &file : record.absentPaths) {
                if (untouched(file)) {
                    continue;
                }
                // A song gone already is not brought back by the undo: one
                // that comes there meanwhile is another program's (#583).
                std::error_code ec;
                if (infrastructure::undoComparesByEnds(pathFromUtf8(file), std::numeric_limits<std::uintmax_t>::max())
                    && !infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(file)), ec) && !ec) {
                    ctx.noteOnlyWhereFree(file);
                }
                protect(file);
                if (infrastructure::isAnalysisFilePath(file)) {
                    analysisFilesCovered.insert(file);
                }
            }
        }
    }

    // Damaged, so not copied: one the person has not said yes to, a song
    // known by its ends say, is asked about now; the rest are read once more.
    // Nothing is written yet (#428). After a finished save too: a database's
    // first page and its time, which the check before went by, can read as
    // the save left them over damage further in (#527).
    if ((m_cutOffMode || m_after) && !uncopied.empty()) {
        for (const std::string &file : uncopied) {
            m_uncopied.insert(application::normalizedPathKey(file));
        }
        if (auto refusal = refusalOrQuestion(ctx, false)) {
            return refuse(std::move(*refusal));
        }
    }

    // The list of pending deletions, rewritten at the end, is copied before
    // anything is restored: damaged, it refuses the undo while the stick is
    // as it was. Later, a damaged file already replaced could not go back
    // (#295). Inside this change, so a rollback of it puts the list back
    // along with the catalogs.
    const QString &catalogPath = ctx.rekordboxPath().isEmpty() ? ctx.enginePath() : ctx.rekordboxPath();
    std::string pendingPath;
    if (!catalogPath.isEmpty()) {
        const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(catalogPath.toStdString());
        pendingPath = pathToUtf8(infrastructure::paths::stickPendingDeletions(pathFromUtf8(stickRoot)));
        ctx.protectForThisChange(pendingPath);
    }

    std::vector<std::string> ids;
    for (const UndoableBackup &backup : m_backups) {
        ids.push_back(backup.id.toStdString());
    }
    // What they hold is kept first, for the question before each is replaced:
    // the backups are checked and one more copy is made until then (#500). A
    // damaged one has no content to go by, but its time tells by now (#517).
    if (!m_cutOffMode && !m_after) {
        std::vector<std::string> unread;
        for (const std::string &file : uncopied) {
            if (infrastructure::isLibraryFile(file)) {
                unread.push_back(file);
            }
        }
        if (!unread.empty()) {
            const std::string root = stickRootOfBackups();
            TimeWaited waited = waitUntilTimeTells(ctx, root, unread, std::chrono::seconds(15));
            if (waited.stop) {
                return refuse(std::move(*waited.stop));
            }
            for (const std::string &file : unread) {
                const auto was = asCompared.find(file);
                waited.changed = waited.changed || was == asCompared.end()
                    || !infrastructure::StickDatabaseStamp::fileStamp(pathFromUtf8(file), 100).sameAsFarAsRead(was->second);
            }
            if (!waited.held.empty() || waited.changed || !waited.tells) {
                ctx.setUndoRefusal(SaveContext::UndoRefusal::CannotCheck);
                ctx.log().record("undo: stopped before it wrote anything, a library that does not read was written or is open");
                return refuse(ChangeOutcome::failure(
                    (m_keepWrittenTimes ? QString() : QStringLiteral("Undo Last Save stopped: "))
                    + QStringLiteral("%1 could not be put back: %2. Nothing was changed.%3")
                          .arg(waited.held.empty() ? namedOnStick(unread, root) : namedOnStick({waited.held}, root),
                               waited.held.empty() ? QStringLiteral("another program is still writing there")
                                                   : QString::fromStdString(waited.heldBy) + QStringLiteral(" has it open"),
                               m_keepWrittenTimes ? QString() : closeProgram(waited.heldBy))));
            }
            timeTells = std::move(waited.ahead);
        }
    }
    libraries.goByTimesAhead(timeTells);
    for (const std::string &file : recordFilesOf(m_backups)) {
        if (infrastructure::isLibraryFile(file)) {
            libraries.look(file);
        }
    }
    // The libraries once more: the check above may have read songs for
    // minutes, and the copying took its time too, and rekordbox on this
    // computer may have saved to one meanwhile (#491).
    if (auto refusal = refusalOverNewerWork(ctx, true)) {
        // A question is asked about everything at once.
        if (m_cutOffMode || ctx.undoRefusal() == SaveContext::UndoRefusal::AskFirst) {
            refusal = refusalOverNewerWork(ctx);
        }
        if (refusal) {
            return refuse(std::move(*refusal));
        }
    }
    if (auto refusal = refusalOverOtherLibraries(ctx, otherLibraries)) {
        return refuse(std::move(*refusal));
    }
    // Closed or pulled halfway, this undo is offered again (#271). With a
    // damaged file, only once the backups are checked, below.
    if (uncopied.empty() && !ctx.noteUndoInProgress(ids, m_lookAtNote || m_keepWrittenTimes)) {
        return refuse(refusalWithoutNote(ctx));
    }
    // Until the end says how the record is (logRecordInStep): the stick may
    // be pulled between two files, and the last line there is the undone
    // save's.
    ctx.log().record(infrastructure::local::RecordNotInStepLogLine);
    ctx.log().sync();

    // Stopped halfway, the save loop puts back what differs from its copy. A
    // library another program saved to is told of first, also one this undo
    // never came to, so that its work stays.
    struct TellOnStop {
        infrastructure::LibraryWatch *libraries;
        ~TellOnStop()
        {
            if (!libraries) {
                return;
            }
            // Out of a destructor an exception would end Seabass, halfway
            // through an undo. One not told of is then put back from its copy
            // like the others.
            try {
                libraries->noteChanged();
            } catch (...) {
            }
        }
    } tellOnStop{&libraries};
    int restored = 0;
    std::size_t kept = 0;
    const std::set<std::string> uncopiedAtFirst = uncopied;
    std::set<std::string> uncopiedByRestores;
    for (auto it = m_backups.rbegin(); it != m_backups.rend(); ++it) {
        // The root the backup came with; failing that, the one its folder's spelling gives.
        const std::string root = it->stickRoot.isEmpty()
            ? infrastructure::backup::stickRootForBackupDir(it->backupDir.toStdString())
            : it->stickRoot.toStdString();
        infrastructure::backup::FilesystemBackupStore store(it->backupDir.toStdString(), root);
        // A record whose last addition was torn (a crash or a pull during
        // that save) restores what it had recorded before it; said in the
        // stick's log, whichever way the restore goes.
        store.setArchiveRepairLog([&ctx](const std::string &note) { ctx.log().record("undo: " + note); });
        // Over the yes of the person, checked above: a song the save moved
        // goes back to its old place as it is now (#418).
        std::set<std::string> saidYesTo;
        for (const auto &[key, state] : m_allowedOver) {
            saidYesTo.insert(key);
        }
        store.setMoveBackChanged(std::move(saidYesTo));
        store.setLibraryWatch(&libraries);
        store.setLeaveOnStick(m_left);
        // Nor is a file replaced that turns out damaged only now: the next
        // press asks about it (#428). One replaced by a newer backup of this
        // undo stays so, as at any other stop. A database's logs go with it.
        // Carry On's put-back is not in this mode: it still goes on over a
        // file that turns damaged as it is copied, without asking.
        if (m_cutOffMode) {
            std::set<std::string> known = m_uncopied;
            for (const std::string &file : uncopied) {
                for (const char *log : {"-wal", "-shm", "-journal"}) {
                    known.insert(application::normalizedPathKey(file + log));
                }
            }
            store.setMayReplaceDamaged(std::move(known));
        }
        // Their time was made sure of before the person was asked (#517).
        std::set<std::string> doNotRead = m_uncopied;
        for (const std::string &file : uncopied) {
            doNotRead.insert(application::normalizedPathKey(file));
        }
        store.setDamaged(std::move(doNotRead), timeTells);
        // A damaged file has no copy to go back to, so with one every backup
        // is checked before anything is replaced (#428). Should the file read
        // again by the time it is replaced, restore() copies it right then,
        // into its own record, which stays; the rollback doesn't know of that
        // copy and leaves the file as the undo made it.
        QString at = it->id;
        bool checksOut = true;
        if (!uncopied.empty() && it == m_backups.rbegin()) {
            // One store checks them all. A save keeps its backups in one folder.
            if (std::any_of(m_backups.begin(), m_backups.end(),
                            [&](const UndoableBackup &backup) { return backup.backupDir != it->backupDir; })) {
                ctx.log().record("undo: refused, a file is damaged and the backups are in more than one folder");
                return ChangeOutcome::failure(QStringLiteral(
                    "A file on the stick is damaged, and the backups of that save are in more than one folder, so Seabass "
                    "can't check them all before it starts. Nothing was changed. If you have a full backup of this stick, "
                    "press Restore\u2026 in Manage Backups."));
            }
            QElapsedTimer sinceSaid;
            std::string refusedAt;
            checksOut = store.mayRestoreAll({ids.rbegin(), ids.rend()}, [&](std::size_t done, std::size_t total) {
                if (!sinceSaid.isValid() || sinceSaid.elapsed() >= 1000) {
                    ctx.status(QStringLiteral("Checking the backups of that save (%1 of %2 files)").arg(done).arg(total));
                    sinceSaid.start();
                }
                return !ctx.cancel().cancelled();
            }, &refusedAt);
            if (checksOut) {
                // That took a while too, and it is the last moment with
                // nothing written.
                if (auto refusal = refusalOverOtherLibraries(ctx, otherLibraries)) {
                    return refuse(std::move(*refusal));
                }
                if (!ctx.noteUndoInProgress(ids, m_lookAtNote || m_keepWrittenTimes)) {
                    return refuse(refusalWithoutNote(ctx));
                }
            } else {
                if (ctx.cancel().cancelled()) {
                    return cancelledWhileChecking(ctx, m_keepWrittenTimes);
                }
                if (auto pull = m_keepWrittenTimes ? std::nullopt : refusalForAPull(ctx, root)) {
                    return std::move(*pull);
                }
                at = QString::fromStdString(refusedAt);
            }
        }
        // Each file put back is a sign of life for the save's watchdog, and
        // the page hears of it a few times a second (#482): an undo of
        // thousands of files takes minutes on a slow stick, and said
        // nothing until the last was back. Not every file to the page, as
        // a status also flushes the stick's log.
        QElapsedTimer sincePuttingBackSaid;
        store.setRestoreProgress([&ctx, &sincePuttingBackSaid](std::size_t done, std::size_t total) {
            const QString text = QStringLiteral("Putting back file %L1 of %L2").arg(done).arg(total);
            save_activity::stage(QStringLiteral("undo: ") + text);
            if (!sincePuttingBackSaid.isValid() || sincePuttingBackSaid.elapsed() >= 250 || done == total) {
                ctx.status(text);
                sincePuttingBackSaid.start();
            }
        });
        const bool ok = checksOut && store.restore(it->id.toStdString());
        // The files this restore moved (#103) go back if a later restore
        // of this undo fails, or the save does: an undo is all or nothing
        // for moves as for files. Their notes are in the restore's own
        // pre-restore record, so none is written here. After a restore
        // that failed, the ones it could not move back itself.
        for (const auto &moved : store.lastRestoreMoves()) {
            ctx.noteMovedForRollback(moved.from, moved.to, moved.sizeBytes);
        }
        if (!ok) {
            // The pre-restore copies of the records that did go through
            // stay: the save loop rolls those files back next, and if that
            // fails too the copies are the only record of what was there.
            // The store removes a copy itself only when its restore wrote
            // nothing at all.
            // The store says what went wrong -- a damaged archive and a
            // stick with no room for the files read the same "false" and
            // used to be reported alike, as an unreadable backup (#27).
            // A restore that fails moves back the files it had moved
            // (#103); only when it could not is the second sentence untrue,
            // and then the store's own message names the files instead.
            // Nor is it said with a damaged file among them: replaced, that
            // one stays, and the rollback names it (#295).
            const QString keptNothing = !checksOut ? QStringLiteral(" Nothing was changed.")
                : store.lastRestoreLeftFilesMoved() || !uncopied.empty() ? QString()
                : KeptNothing;
            if (const auto &unwritten = store.lastRestoreUnwritten()) {
                // By what it is; the paths are in the log.
                ctx.log().record("undo: stopped at backup " + at.toStdString() + ": " + store.lastRestoreError());
                // A log that stayed is not the library. One that another
                // program changed is told as the library they changed, as the
                // save loop looks for it.
                const bool onlyItsLog = unwritten->toRemove && !unwritten->changed
                    && (unwritten->file.ends_with("-wal") || unwritten->file.ends_with("-journal"));
                return ChangeOutcome::failure((m_keepWrittenTimes ? QString() : QStringLiteral("Undo Last Save stopped: "))
                                              + QStringLiteral("%1 could not be %2: %3.%4%5")
                                                  .arg((onlyItsLog ? QStringLiteral("a change log beside ") : QString())
                                                           + namedOnStick({unwritten->file}, root),
                                                       unwritten->toRemove ? QStringLiteral("removed") : QStringLiteral("put back"),
                                                       QString::fromStdString(unwritten->why), keptNothing,
                                                       m_keepWrittenTimes ? QString()
                                                           : unwritten->couldNotLook ? QString(TryAgainSoon)
                                                           : unwritten->heldOpen ? QString(CloseThatProgram)
                                                                                 : QString()));
            }
            if (const auto &stuck = store.lastRestoreStuckMove(); stuck && !m_keepWrittenTimes) {
                // What to do by hand, with the folders; the paths are in the log.
                // The check before the first write looks at the stick as the
                // undo of the newer backups would leave it. No save puts back,
                // in a newer one, the name an older one moved a file from.
                ctx.log().record("undo: stopped at backup " + at.toStdString() + ": " + store.lastRestoreError()
                                 + (checksOut ? "" : " (on the stick as undoing the newer backups would leave it)"));
                // Pulled just now, it reads as in neither.
                if (auto pull = restored == 0 ? refusalForAPull(ctx, root) : std::nullopt) {
                    return std::move(*pull);
                }
                const auto place = [&root](const std::string &file) {
                    const std::filesystem::path path = pathFromUtf8(file);
                    return QString::fromStdString(
                        pathToGenericUtf8(root.empty() ? path : path.lexically_relative(pathFromUtf8(root))));
                };
                const QString now = stuck->inBoth
                    ? QStringLiteral("there is a file in both places. Move the one you don't want off the stick, then press "
                                     "Undo Last Save again.")
                    : QStringLiteral("the file is in neither place. Put it back in one of them, then press Undo Last Save "
                                     "again. If you don't have it any more, you can restore a full backup of this stick "
                                     "from before that save in Manage Backups.");
                return ChangeOutcome::failure(QStringLiteral("Undo Last Save stopped: that save moved %1 to %2, and now %3%4")
                                                  .arg(place(stuck->from), place(stuck->to), now, keptNothing));
            }
            if (const std::string &file = store.lastRestoreFoundDamaged(); !file.empty()) {
                ctx.log().record("undo: stopped at backup " + at.toStdString() + ", " + file + " does not read any more: "
                                 + store.lastRestoreError());
                return ChangeOutcome::failure(
                    QStringLiteral("Undo Last Save stopped: Seabass can't read %1 any more.%2 Press Undo Last Save again: "
                                   "Seabass then asks before it replaces what it can't read.")
                        .arg(namedOnStick({file}, root),
                             restored == 0 ? QStringLiteral(" Nothing was changed.") : keptNothing));
            }
            const auto &room = store.lastRestoreShortOfRoom();
            if (!m_keepWrittenTimes && (room || store.lastRestoreBackupUnreadable())) {
                ctx.log().record("undo: refused at backup " + at.toStdString() + ": " + store.lastRestoreError());
                // A pull reads as a backup that is not whole.
                if (auto pull = restored == 0 ? refusalForAPull(ctx, root) : std::nullopt) {
                    return std::move(*pull);
                }
                // With one put back before it, the save loop takes that back.
                const QString nothing = restored == 0 ? QStringLiteral(" Nothing was changed.") : keptNothing;
                if (room) {
                    return ChangeOutcome::failure(
                        QStringLiteral("Undo Last Save needs about %1 MB free on the stick, and %2 MB are free.%3 Remove "
                                       "files from the stick that aren't part of your music library, then press Undo Last "
                                       "Save again.")
                            .arg(tenthsOfMegabytes(room->needed, true), tenthsOfMegabytes(room->available, false), nothing));
                }
                return ChangeOutcome::failure(
                    (restored == 0 ? QStringLiteral("Seabass can't read the backup of that save, so nothing was changed.")
                                   : QStringLiteral("Seabass can't read the backup of that save.") + keptNothing)
                    + QStringLiteral(" If you have a full backup of this stick, press Restore\u2026 in Manage Backups."));
            }
            return ChangeOutcome::failure(QStringLiteral("Undo Last Save stopped at backup %1: %2.%3")
                                              .arg(at, QString::fromStdString(store.lastRestoreError()), keptNothing));
        }
        restored++;
        for (const std::string &file : store.lastRestoreUncopied()) {
            uncopiedByRestores.insert(application::normalizedPathKey(file));
            // A sidecar goes with its damaged database, which is the one
            // the person is told of.
            const auto dash = file.rfind('-');
            if (dash != std::string::npos && file.substr(0, dash).ends_with(".db") && uncopied.contains(file.substr(0, dash))) {
                ctx.log().record("undo: no copy was kept of " + file + ", whose database was damaged on the stick");
                continue;
            }
            uncopied.insert(file);
        }
        kept += store.lastRestoreKept().size();
    }
    tellOnStop.libraries = nullptr;
    ctx.log().record("undo: restored " + std::to_string(restored) + " backup(s) of the last save");
    if (kept > 0) {
        ctx.addSummaryNote((kept == 1 ? QStringLiteral("One analysis file stays")
                                      : QStringLiteral("%1 analysis files stay").arg(kept))
                           + QStringLiteral(" as the last save made it: the file it replaced is no longer on the stick "
                                            "under the name it was set aside with."));
    }

    if (!m_songsLeft.empty()) {
        const bool one = m_songsLeft.size() == 1;
        ctx.addSummaryNote(
            (one ? QStringLiteral("One song that save copied stays on the stick, because Seabass could not read every library there "
                                  "to see whether it is used: %1. If you don't want it, you can delete it there with a file manager.")
                 : QStringLiteral("%1 songs that save copied stay on the stick, because Seabass could not read every library there "
                                  "to see whether they are used: %2. If you don't want them, you can delete them there with a file "
                                  "manager.").arg(m_songsLeft.size()))
                .arg(namesAndFolders(m_songsLeft, stickRootOfBackups())));
        for (const std::string &file : m_songsLeft) {
            ctx.log().record("undo: stays on the stick, copied by that save: " + file);
        }
    }
    if (!m_movedLeft.empty()) {
        ctx.addSummaryNote(
            (m_movedLeft.size() == 1
                 ? QStringLiteral("One song that save moved stays where it is, because Seabass could not read every library on the "
                                  "stick to see whether it is used there: %1.")
                 : QStringLiteral("%1 songs that save moved stay where they are, because Seabass could not read every library on the "
                                  "stick to see whether they are used there: %2.").arg(m_movedLeft.size()))
                .arg(namesAndFolders(m_movedLeft, stickRootOfBackups())));
        for (const std::string &file : m_movedLeft) {
            ctx.log().record("undo: stays where that save moved it: " + file);
        }
    }
    for (const auto &[database, named] : m_namedAgain) {
        std::vector<std::string> gone;
        for (const std::string &file : named.songs) {
            if (!m_left.contains(application::normalizedPathKey(file))) {
                gone.push_back(file);
                ctx.log().record("undo: moved back, though " + database + " was written since that save and names it at " + file);
            }
        }
        if (gone.empty()) {
            continue;
        }
        QString library = named.library;
        library[0] = library[0].toUpper();
        const bool one = gone.size() == 1;
        ctx.addSummaryNote(
            QStringLiteral("%1 was changed since that save and names %2. The undo moved %3 back from there. To have %3 there again, "
                           "open Moved files in Library Health.")
                .arg(library, namesAndFolders(gone, stickRootOfBackups()), one ? QStringLiteral("it") : QStringLiteral("them")));
    }

    // One that read again by the time it was replaced was copied right then,
    // into the restore's own record: nothing to tell of.
    for (const std::string &file : uncopiedAtFirst) {
        if (!uncopiedByRestores.contains(application::normalizedPathKey(file))) {
            uncopied.erase(file);
            ctx.log().record("undo: " + file + " read again when it was replaced, and a copy of it was kept");
        }
    }
    // One that read when it was copied aside and stopped reading while the
    // files went back: the undo went on over it (#540). Stopping would not
    // have spared it: the rollback puts the copy made a moment before over
    // it as well, and writes every file undone so far again, on a stick that
    // is failing. Said apart from the ones damaged from the start.
    std::set<std::string> atFirst;
    for (const std::string &file : uncopiedAtFirst) {
        atFirst.insert(application::normalizedPathKey(file));
    }
    std::vector<std::string> wentBad;
    for (auto file = uncopied.begin(); file != uncopied.end();) {
        if (atFirst.contains(application::normalizedPathKey(*file))) {
            ++file;
            continue;
        }
        ctx.log().record("undo: " + *file + " stopped reading while the undo put files back; no copy was kept of it");
        wentBad.push_back(*file);
        file = uncopied.erase(file);
    }
    if (!wentBad.empty()) {
        bool plural = false;
        const QString names = namedOnStick(wentBad, stickRootOfBackups(), &plural);
        // A file the save added is removed, not put back, so the note says
        // what is true of both. With analysis files kept as that save made
        // them (the note above), not everything is as it was.
        ctx.addSummaryNote(
            (plural ? QStringLiteral("Seabass couldn't read %1 any more while undoing, so it couldn't keep copies of them.")
                    : QStringLiteral("Seabass couldn't read %1 any more while undoing, so it couldn't keep a copy of it."))
                .arg(names)
            + (kept == 0 && m_songsLeft.empty() && m_movedLeft.empty() ? QStringLiteral(" The undo went on, and everything is as it was before that save.")
                         : QStringLiteral(" The undo went on."))
            + QStringLiteral(" The stick may be failing: copy your music off it and use another one."));
    }
    if (!uncopied.empty()) {
        constexpr std::size_t MostNamed = 5;
        QStringList names;
        for (const std::string &file : uncopied) {
            ctx.log().record("undo: no copy was kept of " + file + ", which was damaged on the stick");
            if (static_cast<std::size_t>(names.size()) < MostNamed) {
                names << QString::fromStdString(pathToUtf8(pathFromUtf8(file).filename()));
            }
        }
        if (uncopied.size() > MostNamed) {
            names << QStringLiteral("%1 more").arg(uncopied.size() - MostNamed);
        }
        ctx.addSummaryNote((uncopied.size() == 1 ? QStringLiteral("One file was damaged on the stick")
                                                 : QStringLiteral("%1 files were damaged on the stick").arg(uncopied.size()))
                           + QStringLiteral(" (%1), so no copy was kept before the undo replaced or removed %2. Check the "
                                            "stick for errors.")
                                 .arg(names.join(QStringLiteral(", ")), uncopied.size() == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }

    // A save stopped mid-write (a pull, a crash) can leave writeFileDurablyAtomic()'s
    // temporary beside an analysis file it covered: created, not yet renamed over
    // the real file. Nothing reads it, and the carry-on check counts it as an
    // interrupted write, so the undo takes it away. Only the temps beside analysis
    // files these records cover: never a folder sweep, never another file.
    QStringList leftoversStuck;
    for (const std::string &file : analysisFilesCovered) {
        const std::filesystem::path temp = pathFromUtf8(file + ".tmp-seabass-write");
        // removeEntry() counts a temp that is not there as removed, and takes
        // long Windows paths, so no separate exists() that could fail quietly.
        std::string failure;
        if (!infrastructure::removeEntry(temp, failure)) {
            ctx.log().record("undo: could not remove the interrupted write's leftover " + pathToUtf8(temp) + ": "
                             + failure);
            leftoversStuck << QString::fromStdString(pathToUtf8(temp)) + QStringLiteral(" (")
                    + QString::fromStdString(failure) + QStringLiteral(")");
        }
    }
    if (!leftoversStuck.isEmpty()) {
        // Said, not failed: the undo itself landed, and the leftover is clutter
        // nothing reads. Last, so a more important warning from another hook
        // (the pending deletions list) is the one the user sees first.
        ctx.onFinishLast([leftoversStuck](bool ok) {
            if (ok) {
                throw SaveTidyUpFailed(
                    (QStringLiteral("Your library is back. The temporary file(s) an interrupted save left beside "
                                    "analysis files could not be removed, because the stick refused the delete: ")
                     + leftoversStuck.join(QStringLiteral(", "))
                     + QStringLiteral(". Nothing reads them; remove them by hand."))
                        .toStdString());
            }
        });
    }

    // A Clean Up save listed the files of the rows it removed in Delete
    // Orphaned Files, each entry naming the backup that holds those rows.
    // The rows are back now, so those files are not orphaned any more;
    // left listed, the page offered to delete files the library uses again
    // (deleting them was refused, but the list said otherwise).
    if (!pendingPath.empty()) {
        std::set<std::string> ids;
        for (const UndoableBackup &backup : m_backups) {
            ids.insert(backup.id.toStdString());
        }
        // An undo that cannot drop these lines leaves the stick saying
        // two different things: the rows are back, and the files they
        // name are still listed as waiting to be deleted.
        //
        // Said out loud, not refused. By the time this runs the catalogs
        // are already restored, and failing here would have the save
        // loop roll that restore back out: the undo undone over a
        // bookkeeping file, on exactly the stick that is full or failing
        // and where getting the library back mattered most. Nothing is
        // destroyed by the stale lines either -- Free Up Space
        // re-checks every entry against the catalogs first and leaves a
        // file that a row still names alone.
        // On the stick the records are on (its root as the records carry it, or as their folder's spelling gives it).
        const std::string manifestRoot = m_backups.empty() ? std::string()
            : !m_backups.front().stickRoot.isEmpty()
                ? m_backups.front().stickRoot.toStdString()
                : infrastructure::backup::stickRootForBackupDir(m_backups.front().backupDir.toStdString());
        leaveOutWhatIsGone(ctx, restoredFiles, pendingPath, manifestRoot);
        if (!infrastructure::cleanup::PendingDeletionManifest(pendingPath, manifestRoot).removeForBackups(ids)) {
            ctx.log().record("undo: the list of files waiting to be deleted could not be updated; it still names "
                             "files this undo put back, which a later pass will leave alone");
            ctx.onFinish([](bool ok) {
                if (ok) {
                    // No promise that this tidies itself up: Delete
                    // Orphaned Files keeps every entry it will not act
                    // on, so these lines stay on the page until a later
                    // save rewrites the list. Saying otherwise would
                    // leave someone waiting for it.
                    throw SaveTidyUpFailed(
                        "Your library is back. The stick's list of files waiting to be deleted could not be "
                        "updated, so it still names files the undo restored. Nothing is deleted on that list "
                        "alone, but those tracks stay on the Free Up Space page for now.");
                }
            });
        }
    }
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
