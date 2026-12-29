// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <cassert>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "application/path_key.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/settle_for_put_back.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

#include "folder_link.hpp"
#include "names_path.hpp"
#include "one_time_step.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
#include "whole_stick.hpp"

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

using namespace seabass::infrastructure::backup;
using seabass::application::BackupOrigin;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::trunc);
    out << content;
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return content;
}

// What a pull takes away, as far as a restore looks: the library folder
// and the manifest of the record being restored. Not the whole stick: the
// restore has the record's archive open, and Windows renames no folder
// above an open file. The manifest is always ".manifest" in the record's
// folder (ManifestFileName in filesystem_backup_store.cpp).
struct PulledStick
{
    fs::path library;
    fs::path manifest;
    fs::path away;

    void pull() const
    {
        fs::create_directories(away);
        fs::rename(library, away / library.filename());
        fs::rename(manifest, away / "manifest");
    }
    void putBack() const
    {
        fs::rename(away / library.filename(), library);
        fs::rename(away / "manifest", manifest);
    }
};

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();
    fs::path root = seabass::testing::scratchRoot() / "seabass_filesystem_backup_store_test";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::create_directories(root / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)

    fs::path backupsDir = root / "Seabass" / "backups";
    fs::path targetFile = root / "m.db";
    writeFile(targetFile, "original contents");

    // Basic backup + restore round trip.
    {
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        auto record = store.backup({pathToUtf8(targetFile)}, "sync");
        assert(!record.id.empty());

        auto records = store.list();
        assert(records.size() == 1);
        assert(records[0].id == record.id);
        assert(records[0].filePaths.size() == 1);
        assert(records[0].filePaths[0] == pathToUtf8(fs::absolute(targetFile)));

        writeFile(targetFile, "corrupted by something later");
        assert(readFile(targetFile) == "corrupted by something later");

        bool restored = store.restore(record.id);
        assert(restored);
        assert(readFile(targetFile) == "original contents");

        // restore() itself backs up what it overwrote first -- the
        // "corrupted" version should now be recoverable too.
        auto afterRestore = store.list();
        assert(afterRestore.size() == 2);
        std::cout << "case 1 (backup + restore round trip, restore backs up what it overwrites) OK\n";
    }

    // Restore puts the file's modification time back, not the moment of the
    // restore: an undo that dates every file "now" makes the stick look
    // freshly edited to the metadata merge rule and the backup advice.
    {
        // Converted with file_clock.hpp, as the store does, so this test builds
        // without stick_tree_walker.cpp just like the store itself.
        const auto fromUnixSeconds = [](std::int64_t seconds) {
            return seabass::infrastructure::toFileClock(
                std::chrono::system_clock::time_point{std::chrono::seconds(seconds)});
        };
        const auto toUnixSeconds = [](fs::file_time_type time) {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       seabass::infrastructure::toSystemClock(time).time_since_epoch())
                .count();
        };
        fs::path dated = root / "dated" / "export.pdb";
        writeFile(dated, "as exported");
        fs::last_write_time(dated, fromUnixSeconds(1'483'254'692));  // 2017-01-01, like a real export
        FilesystemBackupStore store(pathToUtf8(root / "dated" / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(dated)}, "add-cue");
        writeFile(dated, "after the save");
        assert(toUnixSeconds(fs::last_write_time(dated)) > 1'483'254'692);
        assert(store.restore(record.id));
        assert(readFile(dated) == "as exported");
        assert(toUnixSeconds(fs::last_write_time(dated)) == 1'483'254'692);
        std::cout << "case 1c (restore puts the modification time back too) OK\n";
    }

    // One record for many files: files added later join the same backup
    // (same directory, same manifest), and a restore brings all of them
    // back. Same-named files from different directories stay apart.
    {
        fs::remove_all(backupsDir);
        fs::path a1 = root / "a" / "ANLZ0000.EXT";
        fs::path b1 = root / "b" / "ANLZ0000.EXT";
        fs::create_directories(a1.parent_path());
        fs::create_directories(b1.parent_path());
        writeFile(a1, "a original");
        writeFile(b1, "b original");
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        auto record = store.backup({pathToUtf8(a1)}, "junk-cue-cleanup");
        auto grown = store.addToArchive(record.id, {pathToUtf8(b1)});
        assert(grown.id == record.id);
        assert(grown.sizeBytes > record.sizeBytes);
        auto records = store.list();
        assert(records.size() == 1);
        assert(records[0].filePaths.size() == 2);
        writeFile(a1, "a changed");
        writeFile(b1, "b changed");
        assert(store.restore(record.id));
        assert(readFile(a1) == "a original");
        assert(readFile(b1) == "b original");
        bool threw = false;
        try {
            store.addToArchive("no-such-backup", {pathToUtf8(a1)});
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 1b (addToArchive grows one record; restore brings every file back) OK\n";
    }

    // A manifest with no version line is not a shape this build wrote.
    // It used to be read as "version 1"; there is no version 1 any more,
    // so it is refused rather than guessed at.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        auto record = store.backup({pathToUtf8(targetFile)}, "sync");

        fs::path manifestPath = pathFromUtf8(record.path) / ".manifest";
        std::string original = readFile(manifestPath);
        size_t firstNewline = original.find('\n');
        writeFile(manifestPath, original.substr(firstNewline + 1));

        writeFile(targetFile, "should stay untouched");
        assert(!store.restore(record.id));
        assert(readFile(targetFile) == "should stay untouched");
        std::cout << "case 2 (a manifest with no version line is refused) OK\n";
    }

    // A manifest claiming a future format version this build doesn't
    // understand is refused, not misinterpreted.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        auto record = store.backup({pathToUtf8(targetFile)}, "sync");

        fs::path manifestPath = pathFromUtf8(record.path) / ".manifest";
        std::string original = readFile(manifestPath);
        size_t firstNewline = original.find('\n');
        std::string rest = original.substr(firstNewline + 1);
        writeFile(manifestPath, "MANIFEST-VERSION\t999\n" + rest);

        writeFile(targetFile, "should stay untouched");
        assert(!store.restore(record.id));
        assert(readFile(targetFile) == "should stay untouched");
        std::cout << "case 3 (unrecognized manifest version refuses to restore) OK\n";
    }

    // Deleting a single backup removes just that one.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        auto record1 = store.backup({pathToUtf8(targetFile)}, "sync");
        auto record2 = store.backup({pathToUtf8(targetFile)}, "sync");
        assert(store.list().size() == 2);

        bool removed = store.remove(record1.id);
        assert(removed);
        auto remaining = store.list();
        assert(remaining.size() == 1);
        assert(remaining[0].id == record2.id);
        assert(!store.remove(record1.id));  // already gone
        std::cout << "case 4 (deleting one backup leaves the other intact) OK\n";
    }

    // prune(): removes only the oldest backups beyond keepCount, leaves
    // the newest keepCount intact, and returns exactly the bytes freed.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        // Same label for every call, matching case 4's own convention:
        // ids are timestamp-*and*-label-prefixed, so distinct labels
        // created within the same second wouldn't sort chronologically
        // (lexical order would go by label text, not creation order) --
        // the same label instead forces the "-1"/"-2"/... disambiguating
        // suffix (filesystem_backup_store.cpp's own backup() comment),
        // which *does* sort chronologically.
        auto r1 = store.backup({pathToUtf8(targetFile)}, "sync");
        auto r2 = store.backup({pathToUtf8(targetFile)}, "sync");
        auto r3 = store.backup({pathToUtf8(targetFile)}, "sync");
        auto r4 = store.backup({pathToUtf8(targetFile)}, "sync");
        auto r5 = store.backup({pathToUtf8(targetFile)}, "sync");
        assert(store.list().size() == 5);

        auto beforeRecords = store.list();
        std::uint64_t expectedFreed = 0;
        for (const auto &r : beforeRecords) {
            if (r.id == r1.id || r.id == r2.id) {
                expectedFreed += r.sizeBytes;
            }
        }

        auto pruned = store.prune(3);
        assert(pruned.bytesFreed == expectedFreed);
        assert(pruned.bytesFreed > 0);
        assert(pruned.removed == 2);
        assert(pruned.failed == 0);

        auto remaining = store.list();
        assert(remaining.size() == 3);
        for (const auto &r : remaining) {
            assert(r.id != r1.id);  // oldest two: pruned
            assert(r.id != r2.id);
        }
        bool has3 = false, has4 = false, has5 = false;
        for (const auto &r : remaining) {
            if (r.id == r3.id) has3 = true;
            if (r.id == r4.id) has4 = true;
            if (r.id == r5.id) has5 = true;
        }
        assert(has3 && has4 && has5);  // newest three: kept
        std::cout << "case 5 (prune: removes only the oldest backups beyond keepCount) OK\n";
    }

    // prune(): asking to keep at least as many as exist is a genuine
    // no-op -- nothing removed, 0 bytes freed, not an error and not an
    // off-by-one that removes one anyway.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        store.backup({pathToUtf8(targetFile)}, "one");
        store.backup({pathToUtf8(targetFile)}, "two");
        assert(store.list().size() == 2);

        auto keepAll = store.prune(2);
        assert(keepAll.bytesFreed == 0);
        assert(keepAll.removed == 0);
        assert(keepAll.failed == 0);  // nothing to do is not a failure
        assert(store.list().size() == 2);

        auto keepMore = store.prune(10);
        assert(keepMore.bytesFreed == 0);  // keepCount well beyond what exists
        assert(keepMore.removed == 0);
        assert(keepMore.failed == 0);
        assert(store.list().size() == 2);
        std::cout << "case 6 (prune: keepCount >= existing count is a true no-op) OK\n";
    }

    // prune(0): the explicit "keep nothing" edge case removes every
    // backup, not just every-but-one -- worth pinning down since off-
    // by-one bugs love this exact boundary.
    {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        store.backup({pathToUtf8(targetFile)}, "one");
        store.backup({pathToUtf8(targetFile)}, "two");
        assert(store.list().size() == 2);

        auto pruned = store.prune(0);
        assert(pruned.bytesFreed > 0);
        assert(pruned.removed == 2);
        assert(pruned.failed == 0);
        assert(store.list().empty());
        std::cout << "case 7 (prune(0): removes every backup, the true empty-keep edge case) OK\n";
    }

    // remove() must not report a removal it did not make.
    //
    // fs::remove_all() answers static_cast<uintmax_t>(-1) on failure,
    // which is emphatically "> 0", so the old `remove_all(...) > 0`
    // returned TRUE for a removal that failed. Everything that counts
    // removed-against-stayed was counting on that answer.
    //
    // Arranged the way case 8 arranges its refusal: a read-only record
    // directory, so its contents cannot be unlinked. POSIX only, and not
    // as root, for the same reasons.
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        const std::string id = store.backup({pathToUtf8(targetFile)}, "keep-me").id;
        assert(store.list().size() == 1);

        const fs::path recordDir = backupsDir / pathFromUtf8(id);
        const fs::perms originalPerms = fs::status(recordDir).permissions();
        fs::permissions(recordDir, fs::perms::owner_read | fs::perms::owner_exec);

        const bool said = store.remove(id);
        fs::permissions(recordDir, originalPerms);

        assert(!said && "a removal that failed must not report success");
        assert(store.list().size() == 1 && "and the record really is still there");
        std::cout << "case 8b (remove() reports failure when remove_all could not do it) OK\n";
    }
#endif

    // prune(): a backup it selected but could not remove is reported,
    // not passed over in silence.
    //
    // The byte count on its own cannot tell "there was nothing old
    // enough to remove" from "two backups are still there because the
    // filesystem refused" -- both used to come back as zero, and the
    // second is the one worth saying, because the space the user asked
    // for is still gone. A read-only backups folder is the cheapest way
    // to make a real removal fail; on a stick it is a sharing violation
    // or a name the filesystem will not resolve for unlink.
    //
    // POSIX only, and skipped for a run as root: Windows does not
    // refuse a delete for a read-only parent directory the way this
    // needs, and root ignores the permission bits entirely -- either
    // would report this green while proving nothing.
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        store.backup({pathToUtf8(targetFile)}, "one");
        store.backup({pathToUtf8(targetFile)}, "two");
        store.backup({pathToUtf8(targetFile)}, "three");
        assert(store.list().size() == 3);

        // The two oldest are what prune(1) will go for. Made
        // unremovable from the inside -- a read-only record directory,
        // so its own contents cannot be unlinked -- rather than by
        // taking write permission off the folder above, which would let
        // remove_all() empty each record and only then fail, leaving
        // the backup destroyed anyway and nothing to assert about.
        auto before = store.list();  // oldest first
        assert(before.size() == 3);
        const fs::perms originalPerms = fs::status(before[0].path).permissions();
        fs::permissions(before[0].path, fs::perms::owner_read | fs::perms::owner_exec);
        fs::permissions(before[1].path, fs::perms::owner_read | fs::perms::owner_exec);

        auto pruned = store.prune(1);
        fs::permissions(before[0].path, originalPerms);
        fs::permissions(before[1].path, originalPerms);

        assert(pruned.failed == 2);
        assert(pruned.removed == 0);
        assert(pruned.bytesFreed == 0);   // nothing was freed, so nothing is claimed
        assert(store.list().size() == 3);  // and all three really are still there
        std::cout << "case 8 (prune: a removal the filesystem refused is reported, not counted as freed) OK\n";
    }
#endif

    fs::remove_all(root);
    // A stick does not come back at the same mount point after a reboot,
    // and on Windows it gets whatever drive letter is free. Paths on the
    // stick are therefore recorded relative to it, so the same backup
    // restores onto the same stick wherever it turns up.
    {
        fs::path stickA = root / "mount-a";
        fs::path pioneer = stickA / "PIONEER" / "rekordbox";
        fs::path exportPdb = pioneer / "export.pdb";
        writeFile(exportPdb, "original library");

        FilesystemBackupStore store(pathToUtf8(stickA / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(exportPdb)}, "sync");

        // Nothing absolute may have been written down.
        std::string manifest = readFile(stickA / "Seabass" / "backups" / pathFromUtf8(record.id) / ".manifest");
        assert(manifest.find("MANIFEST-VERSION\t4") != std::string::npos);
        assert(!seabass::testing::namesPath(manifest, stickA));
        assert(manifest.find("PIONEER/rekordbox/export.pdb") != std::string::npos);

        // The same stick, now mounted somewhere else entirely.
        fs::path stickB = root / "mount-b";
        fs::rename(stickA, stickB);
        writeFile(stickB / "PIONEER" / "rekordbox" / "export.pdb", "changed since");

        FilesystemBackupStore moved(pathToUtf8(stickB / "Seabass" / "backups"));
        assert(moved.restore(record.id));
        assert(readFile(stickB / "PIONEER" / "rekordbox" / "export.pdb") == "original library");
        // ...and nothing was resurrected at the old mount point.
        assert(!fs::exists(stickA));

        // list() still reports where the file actually is now.
        auto listed = moved.list();
        bool found = false;
        for (const auto &r : listed) {
            for (const auto &fp : r.filePaths) {
                if (fp == pathToUtf8(fs::absolute(stickB / "PIONEER" / "rekordbox" / "export.pdb"))) {
                    found = true;
                }
            }
        }
        assert(found);
        std::cout << "case 9 (stick paths are relative, so a moved stick still restores) OK\n";
    }

    // A file that is genuinely not on the stick keeps its absolute path:
    // making it relative would produce "../../.." nonsense.
    {
        fs::path stick = root / "offstick" / "mount";
        fs::path elsewhere = root / "offstick" / "not-the-stick" / "cues.db";
        writeFile(elsewhere, "local cue store");
        fs::create_directories(stick);

        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(elsewhere)}, "local-restore");
        std::string manifest = readFile(stick / "Seabass" / "backups" / pathFromUtf8(record.id) / ".manifest");
        assert(manifest.find(pathToUtf8(fs::absolute(elsewhere))) != std::string::npos);

        writeFile(elsewhere, "clobbered");
        assert(store.restore(record.id));
        assert(readFile(elsewhere) == "local cue store");
        std::cout << "case 10 (a file off the stick stays absolute) OK\n";
    }

    // ---- archive-backed records --------------------------------------
    // One record, one deflated archive: what a save's backup becomes.
    {
        fs::path stick = root / "arch";
        fs::path a = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        fs::path b = stick / "PIONEER" / "USBANLZ" / "P002" / "ANLZ0000.EXT";
        const std::string aBody(200000, 'a');
        const std::string bBody = "cue at 0:00, and again, and again, and again";
        writeFile(a, aBody);
        writeFile(b, bBody);

        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(a), pathToUtf8(b)}, "stray-cues");
        assert(record.filePaths.size() == 2);
        assert(fs::exists(pathFromUtf8(record.path) / "backup.zip"));
        // Both files are called ANLZ0000.EXT. The loose layout has to
        // rename the second one; the archive tells them apart by path.
        assert(record.filePaths[0] != record.filePaths[1]);

        writeFile(a, "clobbered");
        writeFile(b, "clobbered too");
        assert(store.restore(record.id));
        assert(readFile(a) == aBody);
        assert(readFile(b) == bBody);
        std::cout << "case 12 (an archive record restores both files that share a basename) OK\n";

        // It listed like any other record, and the restore made its own
        // pre-restore backup as the loose path does.
        auto records = store.list();
        bool sawPreRestore = false;
        for (const auto &r : records) {
            if (r.label == "pre-restore") {
                sawPreRestore = true;
            }
        }
        assert(sawPreRestore);
        std::cout << "case 13 (restoring an archive still backs up what it overwrites) OK\n";
    }

    // A damaged archive must refuse rather than half-restore: writing a
    // prefix over a live file is worse than doing nothing.
    {
        fs::path stick = root / "arch-damaged";
        fs::path a = stick / "PIONEER" / "export.pdb";
        writeFile(a, "the original");
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(a)}, "sync");

        fs::path archive = pathFromUtf8(record.path) / "backup.zip";
        fs::resize_file(archive, fs::file_size(archive) / 2);

        writeFile(a, "current contents");
        assert(!store.restore(record.id));
        assert(readFile(a) == "current contents");
        std::cout << "case 14 (a truncated archive refuses to restore) OK\n";
    }

    // A record that cannot give back every file restores none of them.
    // Undo Last Save takes true for "all of it is back"; returning true once
    // any one file was written left a stick half in each state while the
    // undo reported success.
    {
        fs::path stick = root / "arch-one-bad-entry";
        fs::path a = stick / "PIONEER" / "export.pdb";
        fs::path b = stick / "PIONEER" / "USBANLZ" / "ANLZ0000.EXT";
        std::string payload;
        for (int i = 0; i < 4096; ++i) {
            payload.push_back(static_cast<char>((i * 7919) % 251));
        }
        writeFile(a, payload);
        writeFile(b, "analysis before");
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        auto record = store.backup({pathToUtf8(a), pathToUtf8(b)}, "sync");

        // Damage the first entry's data, inside the archive, past its header.
        fs::path archive = pathFromUtf8(record.path) / "backup.zip";
        std::fstream zip(archive, std::ios::in | std::ios::out | std::ios::binary);
        char header[30];
        zip.read(header, 30);
        const auto u16 = [&](int at) {
            return static_cast<unsigned char>(header[at]) | (static_cast<unsigned char>(header[at + 1]) << 8);
        };
        const std::streamoff damageAt = 30 + u16(26) + u16(28) + 64;
        char byte = 0;
        zip.seekg(damageAt);
        zip.read(&byte, 1);
        byte = static_cast<char>(byte ^ 0x5a);
        zip.seekp(damageAt);
        zip.write(&byte, 1);
        zip.close();

        writeFile(a, "pdb now");
        writeFile(b, "analysis now");
        assert(!store.restore(record.id));
        assert(readFile(a) == "pdb now");
        assert(readFile(b) == "analysis now" && "the intact entry is not restored on its own");
        std::cout << "case 14b (one damaged entry: the record restores nothing and says so) OK\n";
    }

    // --- who owns a backup, and therefore who may delete it -----------
    //
    // Automatic records are Seabass's own safety copies and Seabass may
    // release them under space pressure. Anything the user asked for is
    // the user's. Getting this wrong deletes data that cannot be got
    // back, so each rule is checked rather than assumed.
    {
        fs::path stick = root / "origins";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, "one");
        auto auto1 = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, "two");
        auto mine = store.backup({pathToUtf8(a)}, "before-gig", BackupOrigin::UserRequested);
        writeFile(a, "three");
        auto auto2 = store.backup({pathToUtf8(a)}, "sync");

        auto records = store.list();
        assert(records.size() == 3);
        std::map<std::string, BackupOrigin> byId;
        for (const auto &r : records) {
            byId[r.id] = r.origin;
        }
        assert(byId[auto1.id] == BackupOrigin::Automatic);
        assert(byId[mine.id] == BackupOrigin::UserRequested);
        assert(byId[auto2.id] == BackupOrigin::Automatic);
        std::cout << "case 16 (origin survives a round trip through the store) OK\n";

        // keepCount counts automatic records only. Were the user's
        // counted, three of their own backups would push out every
        // safety copy Seabass still needs.
        auto pruned = store.prune(1);
        assert(pruned.bytesFreed > 0);
        assert(pruned.removed == 1);
        assert(pruned.failed == 0);
        assert(fs::exists(pathFromUtf8(mine.path)));   // never Seabass's to delete
        assert(fs::exists(pathFromUtf8(auto2.path)));  // newest automatic, the keepCount survivor
        assert(!fs::exists(pathFromUtf8(auto1.path)));
        std::cout << "case 17 (prune deletes automatic backups and leaves the user's) OK\n";
    }

    // The GUI's Clean Up deletes one backup at a time so it can be
    // cancelled between two, choosing them with pruneCandidates(). It once
    // chose the oldest of every backup instead, and deleted one the user
    // had made (found on Windows, 2026-09-14). So: the same choice as
    // prune(), with the user's backup the oldest of all and in between.
    {
        fs::path stick = root / "candidates";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, "zero");
        auto mineOldest = store.backup({pathToUtf8(a)}, "first-gig", BackupOrigin::UserRequested);
        writeFile(a, "one");
        auto auto1 = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, "two");
        auto mineBetween = store.backup({pathToUtf8(a)}, "before-gig", BackupOrigin::UserRequested);
        writeFile(a, "three");
        auto auto2 = store.backup({pathToUtf8(a)}, "sync");

        auto keepOne = store.pruneCandidates(1);
        assert(keepOne.size() == 1);
        assert(keepOne[0].id == auto1.id);

        auto keepNone = store.pruneCandidates(0);
        assert(keepNone.size() == 2);
        assert(keepNone[0].id == auto1.id);  // oldest first
        assert(keepNone[1].id == auto2.id);
        for (const auto &r : keepNone) {
            assert(r.id != mineOldest.id && r.id != mineBetween.id);
        }

        // keepCount counts automatic backups only: two of them, keep two,
        // nothing to remove even though there are four backups in all.
        assert(store.pruneCandidates(2).empty());
        assert(store.pruneCandidates(10).empty());
        // Choosing removes nothing.
        assert(store.list().size() == 4);
        std::cout << "case 17b (pruneCandidates never chooses a user's backup) OK\n";
    }

    // The Free Up Space page prunes every automatic backup that
    // Undo Last Save cannot use, and only those: the caller names the ones
    // it still needs, and a backup the user made is never chosen, even
    // when it sits between two that are.
    {
        fs::path stick = root / "stale";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, "one");
        auto autoOld = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, "two");
        auto mine = store.backup({pathToUtf8(a)}, "before-gig", BackupOrigin::UserRequested);
        writeFile(a, "three");
        auto autoNew = store.backup({pathToUtf8(a)}, "sync");

        auto keepNewest = store.staleAutomaticRecords({autoNew.id});
        assert(keepNewest.size() == 1);
        assert(keepNewest[0].id == autoOld.id);

        auto keepNothing = store.staleAutomaticRecords({});
        assert(keepNothing.size() == 2);
        assert(keepNothing[0].id == autoOld.id);  // oldest first
        assert(keepNothing[1].id == autoNew.id);
        for (const auto &r : keepNothing) {
            assert(r.id != mine.id);
        }
        // Choosing removes nothing.
        assert(store.list().size() == 3);
        std::cout << "case 17c (staleAutomaticRecords keeps what it is told and every user backup) OK\n";
    }

    // The newest automatic record is what Undo Last Save needs, so the
    // pressure release never takes it however much space is asked for.
    {
        fs::path stick = root / "release";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, std::string(4096, 'x'));
        auto oldest = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, std::string(4096, 'y'));
        auto middle = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, std::string(4096, 'z'));
        auto newest = store.backup({pathToUtf8(a)}, "sync");

        std::uint64_t freed = store.releaseAutomaticBackups(1);
        assert(freed > 0);
        assert(!fs::exists(pathFromUtf8(oldest.path)));  // oldest first
        assert(fs::exists(pathFromUtf8(middle.path)));   // asked for 1 byte, stopped once it had it
        assert(fs::exists(pathFromUtf8(newest.path)));
        std::cout << "case 18 (the release takes the oldest first and stops when satisfied) OK\n";

        // Far more than the records hold: it must still refuse the last one.
        store.releaseAutomaticBackups(1ull << 40);
        assert(fs::exists(pathFromUtf8(newest.path)));
        assert(!fs::exists(pathFromUtf8(middle.path)));
        std::cout << "case 19 (the newest automatic backup is never released) OK\n";

        // Nothing asked for, nothing deleted.
        auto before = store.list().size();
        assert(store.releaseAutomaticBackups(0) == 0);
        assert(store.list().size() == before);
        std::cout << "case 20 (asking for no bytes deletes nothing) OK\n";
    }

    // A save makes one record per kind of change, and Undo Last Save needs
    // all of them. The release right after that save is told which they
    // are and takes neither, even though only one of them is the newest.
    {
        fs::path stick = root / "release-spare";
        fs::path a = stick / "PIONEER" / "export.pdb";
        fs::path b = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, std::string(4096, 'o'));
        writeFile(b, std::string(4096, 'o'));
        // Ids are a timestamp and the label, so records made within one
        // second sort by label. "auto-sync" sorts before the save's two,
        // so it is the oldest whether or not the clock ticked in between.
        auto older = store.backup({pathToUtf8(a)}, "auto-sync");
        writeFile(a, std::string(4096, 'p'));
        auto saveRepair = store.backup({pathToUtf8(a)}, "consistency-repair");
        auto saveOrphans = store.backup({pathToUtf8(b)}, "consistency-delete-orphan");
        const std::string newestOfSave = std::max(saveRepair.id, saveOrphans.id);
        const std::string otherOfSave = std::min(saveRepair.id, saveOrphans.id);

        store.releaseAutomaticBackups(1ull << 40, {saveRepair.id, saveOrphans.id});
        assert(!fs::exists(pathFromUtf8(older.path)));  // not this save's, so it may go
        assert(fs::exists(pathFromUtf8(saveRepair.path)));
        assert(fs::exists(pathFromUtf8(saveOrphans.path)));

        // Without being told, only the newest record survives -- which is
        // exactly how a save used to lose half its undo.
        store.releaseAutomaticBackups(1ull << 40);
        assert(fs::exists((stick / "Seabass" / "backups" / pathFromUtf8(newestOfSave))));
        assert(!fs::exists((stick / "Seabass" / "backups" / pathFromUtf8(otherOfSave))));
        std::cout << "case 20b (the release spares every record of the save that just finished) OK\n";
    }

    // restore() takes a copy of what it is about to overwrite. The user
    // asked for the restore, so that copy is theirs.
    {
        fs::path stick = root / "prerestore";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        writeFile(a, "original");
        auto record = store.backup({pathToUtf8(a)}, "sync");
        writeFile(a, "changed");
        assert(store.restore(record.id));

        bool sawUserOwned = false;
        for (const auto &r : store.list()) {
            if (r.label == "pre-restore") {
                assert(r.origin == BackupOrigin::UserRequested);
                sawUserOwned = true;
            }
        }
        assert(sawUserOwned);
        // And the pressure release must not be able to take it.
        store.releaseAutomaticBackups(1ull << 40);
        bool stillThere = false;
        for (const auto &r : store.list()) {
            stillThere = stillThere || r.label == "pre-restore";
        }
        assert(stillThere);
        std::cout << "case 22 (a restore's undo copy belongs to the user) OK\n";
    }

    // The manifest's own header lines are bookkeeping, not content. The
    // parser turns any line it does not recognise into a backed-up file
    // entry, so a header it forgets about comes back as a file to restore.
    {
        fs::path stick = root / "marker";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(a, "payload");
        auto record = store.backup({pathToUtf8(a)}, "sync");

        bool seen = false;
        for (const auto &listed : store.list()) {
            if (listed.id != record.id) {
                continue;
            }
            seen = true;
            assert(listed.filePaths.size() == 1);
            assert(listed.filePaths.front().find("export.pdb") != std::string::npos);
            assert(listed.origin == BackupOrigin::Automatic);
            // The record is one deflated archive, so its size is the
            // archive's -- not the payload's, and not zero.
            assert(listed.sizeBytes > 0);
            assert(fs::exists(pathFromUtf8(listed.path) / "backup.zip"));
        }
        assert(seen);
        std::cout << "case 23 (manifest headers are not read back as files to restore) OK\n";
    }

    // Only the store's own records are records. A folder someone put
    // under Seabass/backups/ used to be listed as an automatic backup
    // that sorted first, and prune() removed it.
    {
        fs::path foreignDir = root / "Seabass2" / "backups";
        fs::create_directories(foreignDir / "0-my-own-folder");
        writeFile(foreignDir / "0-my-own-folder" / "precious.txt", "mine");
        FilesystemBackupStore store(pathToUtf8(foreignDir));
        fs::path victim = root / "victim.db";
        writeFile(victim, "v1");
        store.backup({pathToUtf8(victim)}, "sync");
        store.backup({pathToUtf8(victim)}, "sync");
        assert(store.list().size() == 2);
        store.prune(1);
        assert(fs::exists(foreignDir / "0-my-own-folder" / "precious.txt"));
        assert(store.list().size() == 1);
        // A directory holding only backup.zip is a backup that died before
        // its manifest, not a record: not listed, so neither offered to
        // restore from nor counted as automatic by prune. Earlier builds
        // left such directories on sticks, and unlisted they were space
        // nobody could reclaim, so prune sweeps them once their own
        // timestamp id is a day old; a younger one waits (a backup may
        // still be writing it), and a folder that is not the store's --
        // no timestamp, or no archive -- is never touched.
        const std::string young = store.backup({pathToUtf8(victim)}, "sync").id;
        fs::remove(foreignDir / young / ".manifest");
        fs::create_directories(foreignDir / "20200101T000000-add-cue");
        writeFile(foreignDir / "20200101T000000-add-cue" / "backup.zip", "not really a zip, but the store's own file name");
        fs::create_directories(foreignDir / "1-not-ours");
        writeFile(foreignDir / "1-not-ours" / "backup.zip", "not really a zip, but the store's own file name");
        assert(store.list().size() == 1 && "none of the three manifest-less directories is a record");
        store.prune(1);
        assert(!fs::exists(foreignDir / "20200101T000000-add-cue") && "an old dead record is swept");
        assert(fs::exists(foreignDir / pathFromUtf8(young)) && "a young one is left for a backup that may still be writing it");
        assert(fs::exists(foreignDir / "1-not-ours") && "a folder without the store's timestamp id is not touched");
        assert(fs::exists(foreignDir / "0-my-own-folder" / "precious.txt") && "nor a folder without an archive");
        std::cout << "case: a directory without a manifest is not a record and survives prune OK\n";
    }

    // A record whose manifest cannot be STATTED is not a dead record.
    //
    // sweepDeadRecords() calls a directory dead when it holds an archive
    // and no manifest, and is_regular_file() reports "not there" and "I
    // could not look" identically. So a transient stat failure on a
    // complete, valid backup over a day old read as "archive with no
    // manifest" and remove_all()'d somebody's backup. It runs from
    // releaseAutomaticBackups() on every save to a tight stick.
    //
    // Arranged by making the record directory unsearchable, which is
    // what makes a stat of a file inside it fail with something other
    // than ENOENT. POSIX only, and not as root.
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        fs::path deadDir = root / "Seabass-stat-fails" / "backups";
        fs::create_directories(deadDir);
        FilesystemBackupStore store(pathToUtf8(deadDir));
        const fs::path oldRecord = deadDir / "20200101T000000-sync";
        fs::create_directories(oldRecord);
        writeFile(oldRecord / "backup.zip", "an archive");
        writeFile(oldRecord / ".manifest", "and its manifest, so this record is COMPLETE");

        // A symlink loop, so the MANIFEST's stat fails with something
        // other than ENOENT while the ARCHIVE's still succeeds. That
        // separation is the whole point: making the directory
        // unsearchable fails both stats, and then `!hasArchive` saves
        // the record whether or not the guard is there -- which is how
        // the first version of this case passed against the bug.
        fs::remove(oldRecord / ".manifest");
        fs::create_symlink(".manifest", oldRecord / ".manifest");
        std::error_code loopEc;
        const bool loops = !fs::is_regular_file(oldRecord / ".manifest", loopEc) && loopEc
                           && loopEc != std::errc::no_such_file_or_directory;
        assert(loops && "the manifest stat must fail with a real error for this case to mean anything");
        assert(fs::is_regular_file(oldRecord / "backup.zip") && "and the archive's stat must still work");

        store.prune(10);  // sweepDeadRecords() runs first inside prune()

        assert(fs::exists(oldRecord) && "a record whose manifest could not be statted is not swept");
        assert(fs::exists(oldRecord / "backup.zip") && "and its archive is still there");
        std::cout << "case: a stat that failed does not make a record dead OK\n";
    }
#endif

    // A database restored next to a stale -wal or -journal would have
    // those frames replayed over it on the next open. Restore removes
    // the sidecars the archive does not itself contain.
    {
        fs::path walDir = root / "Seabass3" / "backups";
        FilesystemBackupStore store(pathToUtf8(walDir));
        fs::path db = root / "wal" / "exportLibrary.db";
        writeFile(db, "generation 1");
        auto record = store.backup({pathToUtf8(db)}, "sync");
        writeFile(db, "generation 2");
        writeFile(root / "wal" / "exportLibrary.db-wal", "frames from generation 2");
        writeFile(root / "wal" / "exportLibrary.db-shm", std::string(32, '\0'));
        assert(store.restore(record.id));
        assert(readFile(db) == "generation 1");
        assert(!fs::exists(root / "wal" / "exportLibrary.db-wal"));
        assert(!fs::exists(root / "wal" / "exportLibrary.db-shm"));
        std::cout << "case: restoring a database removes stale sidecars beside it OK\n";

        // What a put-back a pull stopped left beside the database goes with
        // the next one, also where no log is there to settle (#418). Never
        // while the stick is gone.
        const fs::path leftWhole = root / "wal" / "exportLibrary.db.seabass-restored";
        const fs::path leftHalf = root / "wal" / "exportLibrary.db.seabass-restored.tmp-seabass-write";
        writeFile(leftWhole, "generation 1");
        writeFile(leftHalf, "gener");
        seabass::infrastructure::DatabasePutBack gone;
        gone.target = db;
        gone.stickGone = [] { return true; };
        std::string failure;
        std::function<seabass::infrastructure::MayReplace()> stillSame;
        // One that stops before it writes says nothing of an earlier file.
        writeFile(root / "wal" / "exportLibrary.db-wal", "frames");
        seabass::infrastructure::noteCouldNotLook();
        assert(seabass::infrastructure::settleForPutBack(gone, failure, stillSame)
               == seabass::infrastructure::PutBackPrepared::Failed);
        assert(seabass::infrastructure::whyNotWritten() == "it could not be written");
        fs::remove(root / "wal" / "exportLibrary.db-wal");
        assert(fs::exists(leftWhole) && fs::exists(leftHalf) && "a stick that is gone is not touched");
        writeFile(db, "generation 3");
        assert(store.restore(record.id) && readFile(db) == "generation 1");
        assert(!fs::exists(leftWhole) && !fs::exists(leftHalf) && "the leftovers of a cut-off put-back are gone");
        std::cout << "case: a restore removes what a cut-off one left beside the database OK\n";

        // Another program has it open with no sharing at the look right
        // before the replace: not now, and not that it is the same (#492).
        {
            using seabass::infrastructure::MayReplace;
            const seabass::testing::OneTimeStep step(std::chrono::seconds(0));
            seabass::infrastructure::DatabasePutBack here;
            here.target = db;
            here.stickGone = [] { return false; };
            std::function<MayReplace()> mayReplace;
            assert(seabass::infrastructure::settleForPutBack(here, failure, mayReplace)
                   == seabass::infrastructure::PutBackPrepared::Ready);
            assert(mayReplace() == MayReplace::Yes);
            const auto holds = [&](const std::string &file) { return file == pathToUtf8(db); };
            seabass::infrastructure::fileIsUnreadableForTesting() = holds;
            seabass::infrastructure::fileIsOpenForTesting() = holds;
            const MayReplace whileHeld = mayReplace();
            seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            assert(whileHeld == MayReplace::NotNow);
            assert(mayReplace() == MayReplace::Yes && "let go and not written");
            std::cout << "case: a database held with no sharing is not replaced yet OK\n";
        }

        // A virus scanner has the database for a moment while its log is
        // put aside: that is waited for, though the log itself is free.
        // And the other way round, for the replace that follows.
        {
            using seabass::infrastructure::MayReplace;
            using Clock = std::chrono::steady_clock;
            const seabass::testing::OneTimeStep step(std::chrono::seconds(0));
            const fs::path log = root / "wal" / "exportLibrary.db-wal";
            Clock::time_point until{};
            const auto heldNow = [&until](const fs::path &held) {
                const auto holds = [&until, name = pathToUtf8(held)](const std::string &file) {
                    return file == name && Clock::now() < until;
                };
                seabass::infrastructure::fileIsUnreadableForTesting() = holds;
                seabass::infrastructure::fileIsOpenForTesting() = holds;
            };
            writeFile(db, "generation 4");
            writeFile(log, "frames");
            seabass::infrastructure::DatabasePutBack briefly;
            briefly.target = db;
            briefly.stickGone = [] { return false; };
            briefly.writeTo = [&](const std::string &path) {
                writeFile(pathFromUtf8(path), "generation 1");
                until = Clock::now() + std::chrono::milliseconds(200);
                return true;
            };
            heldNow(db);
            seabass::infrastructure::setSettleForPutBackHooksForTesting({}, {}, true);
            std::function<MayReplace()> notAsked;
            failure.clear();
            const auto prepared = seabass::infrastructure::settleForPutBack(briefly, failure, notAsked);
            seabass::infrastructure::setSettleForPutBackHooksForTesting({}, {}, false);
            if (prepared != seabass::infrastructure::PutBackPrepared::Written) {
                std::cerr << "held for 200 ms and not put back: " << failure << "\n";
            }
            assert(prepared == seabass::infrastructure::PutBackPrepared::Written);
            assert(readFile(db) == "generation 1" && !fs::exists(log));

            const fs::path from = root / "wal" / "from.db";
            writeFile(from, "generation 5");
            until = Clock::now() + std::chrono::milliseconds(200);
            heldNow(log);
            const bool replaced = seabass::infrastructure::copyFileDurablyAtomic(
                pathToUtf8(from), pathToUtf8(db), seabass::infrastructure::WhenOpen::Wait,
                [&] { return Clock::now() < until ? MayReplace::NotNow : MayReplace::Yes; });
            // And a log that goes back while its database is held.
            until = Clock::now() + std::chrono::milliseconds(200);
            heldNow(db);
            const bool logReplaced = seabass::infrastructure::copyFileDurablyAtomic(
                pathToUtf8(from), pathToUtf8(log), seabass::infrastructure::WhenOpen::Wait,
                [&] { return Clock::now() < until ? MayReplace::NotNow : MayReplace::Yes; });
            assert(logReplaced && readFile(log) == "generation 5");
            fs::remove(log);
            seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            assert(replaced && readFile(db) == "generation 5" && "the log was held, not the database");
            writeFile(db, "generation 1");
            std::cout << "case: a short hold of the database or its log is waited for OK\n";
        }

        // Another program has it to itself from before the first look, or
        // from the moment Seabass makes its copy, which then fails, and has
        // written it by the time the content to put back is there. A log it had
        // to itself as well may be its own and stays; ours goes aside (#492).
        for (const bool theirLogToo : {true, false}) {
            using Clock = std::chrono::steady_clock;
            const fs::path held = root / "wal" / "held.db";
            const fs::path log = root / "wal" / "held.db-journal";
            const fs::path noLog = root / "wal" / "held.db-wal";
            static const std::string Magic("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7", 8);
            writeFile(held, "generation 1");
            writeFile(log, Magic + "a log");
            bool holds = theirLogToo;
            bool notRead = false;
            const auto isHeld = [&](const std::string &file) {
                return holds && (file == pathToUtf8(held) || (theirLogToo && file == pathToUtf8(log)));
            };
            // SQLite is not let at it, try after try, without a hold that a
            // look between them would find. The hold begins in the last one.
            std::optional<Clock::time_point> first;
            const auto beforeOpen = [&](const std::string &) {
                first = first.value_or(Clock::now());
                notRead = true;
                if (Clock::now() - *first > std::chrono::milliseconds(1700)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    holds = true;
                    fs::create_directory(noLog);  // no copy can be made
                }
            };
            seabass::infrastructure::DatabasePutBack theirs;
            theirs.target = held;
            theirs.stickGone = [] { return false; };
            theirs.writeTo = [&](const std::string &path) {
                assert(holds && "held until now");
                fs::remove(noLog);
                writeFile(held, "theirs, generation 2");
                holds = false;
                writeFile(seabass::pathFromUtf8(path), "generation 0");
                return true;
            };
            std::function<seabass::infrastructure::MayReplace()> notAsked;
            seabass::infrastructure::fileIsUnreadableForTesting() = [&](const std::string &file) {
                return isHeld(file) || (file == pathToUtf8(held) && std::exchange(notRead, false));
            };
            seabass::infrastructure::fileIsOpenForTesting() = isHeld;
            seabass::infrastructure::setSettleForPutBackHooksForTesting({}, {}, theirLogToo, beforeOpen);
            const auto prepared = seabass::infrastructure::settleForPutBack(theirs, failure, notAsked);
            seabass::infrastructure::setSettleForPutBackHooksForTesting({}, {}, false);
            seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            assert(prepared == seabass::infrastructure::PutBackPrepared::Failed && readFile(held) == "theirs, generation 2");
            if (theirLogToo) {
                assert(fs::exists(log) && "a log they had to themselves stays");
            } else {
                assert(!fs::exists(log) && "a hold that only the copy met is remembered");
            }
            std::cout << "case: a database held " << (theirLogToo ? "with its log" : "as it is copied") << " and written OK\n";
        }
    }

    // What the watch of an undo, and the undo itself, know (#500).
    {
        using namespace seabass::infrastructure;
        struct Watcher : OpenFileWaitWatcher
        {
            bool theyWrote = false;
            std::string theirs;
            bool changedByAnother(const std::string &file) const override { return !theirs.empty() && file == theirs; }
            std::vector<std::string> older;
            std::vector<std::string> maybeOlder;
            void begins(const std::vector<std::string> &) override {}
            bool stickIsThere() const override { return true; }
            bool changed(bool) override { return theyWrote; }
            bool mayTry() const override { return true; }
            void ends(bool) override {}
            void olderLogStayed(const std::string &log, bool sure) override { (sure ? older : maybeOlder).push_back(log); }
        };
        const fs::path db = root / "watched" / "m.db";
        const fs::path log = root / "watched" / "m.db-journal";
        bool holds = false;
        // Held as the undo looks, let go of and written before it asks: the
        // log beside it is of the older one. One they held as well may be,
        // also when it was let go of right after the look, and so may one an
        // earlier wait saw them write (#517).
        enum class Log { Free, Held, LetGoAtOnce, KnownTheirs };
        for (const Log kind : {Log::Free, Log::Held, Log::LetGoAtOnce, Log::KnownTheirs}) {
            const bool theirLogToo = kind != Log::Free;
            writeFile(db, "generation 1");
            writeFile(log, "a log of generation 1");
            const auto isHeld = [&](const std::string &file) {
                return holds && (file == pathToUtf8(db) || (kind == Log::Held && file == pathToUtf8(log)));
            };
            bool once = kind == Log::LetGoAtOnce;
            fileIsUnreadableForTesting() = [&](const std::string &file) {
                return isHeld(file) || (holds && file == pathToUtf8(log) && std::exchange(once, false));
            };
            fileIsOpenForTesting() = isHeld;
            Watcher watcher;
            watcher.theirs = kind == Log::KnownTheirs ? pathToUtf8(log) : std::string();
            LibraryWatch watch([] { return false; });
            holds = true;
            watch.look(pathToUtf8(db));
            holds = false;
            writeFile(db, "theirs, generation 2");
            std::string why;
            assert(watch.mayReplace(pathToUtf8(db), why) == MayReplace::Changed);
            assert(watcher.older == (theirLogToo ? std::vector<std::string>{} : std::vector<std::string>{pathToUtf8(log)}));
            assert(watcher.maybeOlder == (theirLogToo ? std::vector<std::string>{pathToUtf8(log)} : std::vector<std::string>{}));
        }
        // The same of the undo's own look, as it puts the database back.
        for (const Log kind : {Log::Free, Log::LetGoAtOnce, Log::KnownTheirs}) {
            writeFile(db, "generation 1");
            writeFile(log, std::string("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7", 8) + "a log");
            holds = true;
            bool once = false;
            fileIsOpenForTesting() = [&](const std::string &file) { return holds && file == pathToUtf8(db); };
            fileIsUnreadableForTesting() = [&](const std::string &file) {
                return holds && (file == pathToUtf8(db) || (file == pathToUtf8(log) && std::exchange(once, false)));
            };
            Watcher watcher;
            watcher.theirs = kind == Log::KnownTheirs ? pathToUtf8(log) : std::string();
            DatabasePutBack back;
            back.target = db;
            back.stickGone = [] { return false; };
            back.writeTo = [&](const std::string &path) {
                writeFile(db, "theirs, generation 2");
                holds = false;
                writeFile(seabass::pathFromUtf8(path), "generation 0");
                return true;
            };
            std::string why;
            std::function<MayReplace()> notAsked;
            // From right before its first look on.
            setSettleForPutBackHooksForTesting([&](const std::string &) { once = kind == Log::LetGoAtOnce; }, {}, true);
            const auto prepared = settleForPutBack(back, why, notAsked);
            setSettleForPutBackHooksForTesting({}, {}, false);
            assert(prepared == PutBackPrepared::Failed && readFile(db) == "theirs, generation 2" && !once);
            assert(fs::exists(log) == (kind != Log::Free) && "only a log that is surely older goes aside");
            assert(watcher.older.empty());
            assert(watcher.maybeOlder == (kind == Log::Free ? std::vector<std::string>{} : std::vector<std::string>{pathToUtf8(log)}));
        }
        // Held as the undo first looks at it, written and let go of as it looks
        // at the log: that may be of either (#523).
        {
            writeFile(db, "generation 1");
            writeFile(log, "a log of generation 1");
            const auto isHeld = [&](const std::string &file) {
                if (holds && file == pathToUtf8(log)) {
                    holds = false;
                    writeFile(db, "theirs, generation 2");
                }
                return holds && file == pathToUtf8(db);
            };
            fileIsUnreadableForTesting() = isHeld;
            fileIsOpenForTesting() = isHeld;
            Watcher watcher;
            LibraryWatch watch([] { return false; });
            holds = true;
            watch.look(pathToUtf8(db));
            assert(!holds && "nobody looked at the log");
            std::string why;
            assert(watch.mayReplace(pathToUtf8(db), why) == MayReplace::Changed);
            assert(watcher.older.empty() && watcher.maybeOlder == std::vector<std::string>{pathToUtf8(log)});
        }
        fs::remove(log);
        std::cout << "case: a watched database held at the look says which log is older OK\n";

        // A database the save created, held as the undo comes to remove it,
        // and written: the wait ends without one try, and it stays.
        fs::remove(db);
        FilesystemBackupStore store(pathToUtf8(root / "Seabass4" / "backups"));
        const auto record = store.backup({}, "sync");
        store.recordAbsent(record.id, {pathToUtf8(db)});
        writeFile(db, "generation 1");
        Watcher watcher;
        LibraryWatch watch([] { return false; });
        watch.look(pathToUtf8(db));
        store.setLibraryWatch(&watch);
        int asked = 0;
        const auto isHeld = [&](const std::string &file) {
            if (file != pathToUtf8(db) || !holds) {
                return false;
            }
            if (++asked == 6) {
                writeFile(db, "theirs, generation 2");
                watcher.theyWrote = true;
                holds = false;
            }
            return true;
        };
        fileIsUnreadableForTesting() = isHeld;
        fileIsOpenForTesting() = isHeld;
        // From right before the removal: a look before that would see it.
        FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &) { holds = true; });
        const bool restored = store.restore(record.id);
        FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
        fileIsUnreadableForTesting() = nullptr;
        fileIsOpenForTesting() = nullptr;
        assert(watcher.theyWrote && !restored && fs::exists(db) && readFile(db) == "theirs, generation 2");
        std::cout << "case: a database the save created and another program wrote is not removed OK\n";
    }

    // And a sidecar it could NOT remove fails the restore rather than
    // reporting one. The sweep in #35 filed every -wal/-shm removal
    // under "a generated name, a failure is cleanup noise", which is
    // true everywhere except here: the case above says why, and this is
    // what happens when that removal is refused. On Windows the refusal
    // is ordinary -- something still has the -wal open.
    //
    // Arranged with a non-empty directory in the sidecar's place, which
    // no filesystem will unlink, and which needs no permission games
    // that would have stopped the database write first and proved
    // nothing.
    {
        fs::path walDir = root / "Seabass4" / "backups";
        FilesystemBackupStore store(pathToUtf8(walDir));
        fs::path db = root / "stuck-wal" / "exportLibrary.db";
        writeFile(db, "generation 1");
        auto record = store.backup({pathToUtf8(db)}, "sync");
        writeFile(db, "generation 2");
        const fs::path stuck = root / "stuck-wal" / "exportLibrary.db-wal";
        fs::create_directories(stuck);
        writeFile(stuck / "keeps-it-alive", "not going anywhere");

        // A -wal that cannot be read counts as one with content (#413):
        // it is settled first, and as SQLite cannot, set aside under its
        // own name. Nothing is left at the -wal's name for SQLite to
        // replay; what cannot be removed stays aside.
        fs::path aside = stuck;
        aside += ".seabass-aside";
        assert(store.restore(record.id) && readFile(db) == "generation 1");
        assert(!fs::exists(stuck) && fs::exists(aside / "keeps-it-alive") && "set aside, not removed");
        std::cout << "case: a sidecar that cannot be removed is set aside before the restore OK\n";
    }

#ifndef _WIN32
    // A backup that fails part-way leaves nothing broken behind. The
    // release rig's full-stick check found the opposite: a save refused
    // for lack of space left <backups>/<ts>-add-cue/ holding a truncated
    // backup.zip and no manifest, and Manage Backups listed it as an
    // empty record. Provoked here without a full disk: a write past
    // RLIMIT_FSIZE fails with EFBIG once SIGXFSZ is ignored, which is the
    // same mid-write failure a full stick gives, deterministic, and it
    // binds root as much as anyone.
    {
        struct rlimit unlimited{};
        assert(getrlimit(RLIMIT_FSIZE, &unlimited) == 0);
        const auto xfszBefore = signal(SIGXFSZ, SIG_IGN);
        // Nothing is printed while the limit is on: with stdout sent to a
        // file, a cout past the limit fails too and sets badbit for good,
        // and every later line of this test would silently vanish.
        std::string arranged;
        const auto limitWritesTo = [&](rlim_t bytes) {
            struct rlimit limit = unlimited;
            limit.rlim_cur = bytes;
            assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        };
        const auto liftTheLimit = [&]() { assert(setrlimit(RLIMIT_FSIZE, &unlimited) == 0); };
        // Incompressible, so the archive really is as big as the file and
        // the limit is reached.
        fs::path failRoot = root / "fails";
        fs::path failBackups = failRoot / "Seabass" / "backups";
        fs::path first = failRoot / "m.db";
        const std::string firstContents = seabass::testing::incompressible(64 * 1024, 1);
        writeFile(first, firstContents);
        FilesystemBackupStore store(pathToUtf8(failBackups));
        auto good = store.backup({pathToUtf8(first)}, "sync");
        assert(store.list().size() == 1);

        // A first backup that fails: no record is left behind, and the
        // record made before it is untouched.
        limitWritesTo(4096);
        bool threw = false;
        try {
            store.backup({pathToUtf8(first)}, "add-cue");
        } catch (const std::exception &e) {
            threw = true;
            arranged = e.what();
        }
        liftTheLimit();
        std::cout << "  the backup failed as arranged: " << arranged << '\n';
        assert(threw && "a backup whose archive cannot be written reports the failure");
        std::vector<std::string> left;
        for (const auto &entry : fs::directory_iterator(failBackups)) {
            left.push_back(pathToUtf8(entry.path().filename()));
        }
        assert(left.size() == 1 && left[0] == good.id && "the failed backup's directory is gone, the earlier record stays");
        assert(store.list().size() == 1 && store.list()[0].id == good.id);
        std::cout << "case: a backup that fails part-way leaves no record behind OK\n";

        // An append that fails: the record stays exactly what it was --
        // archive, manifest -- and still restores. Without the cut-back
        // the new entry's bytes trail the old end-of-central-directory
        // and the reader refuses the whole archive, first file included.
        fs::path second = failRoot / "export.pdb";
        writeFile(second, seabass::testing::incompressible(64 * 1024, 2));
        const fs::path archive = pathFromUtf8(good.path) / "backup.zip";
        const fs::path manifest = pathFromUtf8(good.path) / ".manifest";
        const auto archiveBefore = fs::file_size(archive);
        const std::string manifestBefore = readFile(manifest);
        limitWritesTo(archiveBefore + 512);
        threw = false;
        try {
            store.addToArchive(good.id, {pathToUtf8(second)});
        } catch (const std::exception &e) {
            threw = true;
            arranged = e.what();
        }
        liftTheLimit();
        signal(SIGXFSZ, xfszBefore);
        std::cout << "  the append failed as arranged: " << arranged << '\n';
        assert(threw && "an append whose archive cannot be written reports the failure");
        assert(fs::file_size(archive) == archiveBefore && "the archive is cut back to where it was");
        assert(readFile(manifest) == manifestBefore && "the manifest names what the archive holds");
        assert(store.list().size() == 1 && store.list()[0].filePaths.size() == 1);
        writeFile(first, "changed after the failed append");
        assert(store.restore(good.id) && "the record still restores");
        assert(readFile(first) == firstContents);
        std::cout << "case: an append that fails part-way leaves the record as it was OK\n";

        // Trailing bytes from a torn append that never got cut back (a
        // crash or a pull part-way through it): the recorded part is
        // whole, so the tail is cut off, the append goes onto it, and the
        // record holds both files. That it happened is said. (An archive
        // whose recorded part is damaged is still refused; see
        // backup_record_torn_append_test.)
        const std::uintmax_t recordedLength = fs::file_size(archive);
        {
            std::ofstream tail(archive, std::ios::app | std::ios::binary);
            tail << "trailing bytes from a torn append";
        }
        const auto appended = store.addToArchive(good.id, {pathToUtf8(second)});
        assert(appended.filePaths.size() == 2 && "the append goes onto the recorded part");
        assert(store.lastArchiveRepair().find("was incomplete") != std::string::npos);
        assert(fs::file_size(archive) > recordedLength);
        assert(readFile(archive).find("trailing bytes from a torn append") == std::string::npos
               && "the torn tail is cut off, not carried");
        writeFile(first, "changed after the torn append");
        assert(store.restore(good.id) && "the record restores after the torn tail is cut off");
        assert(readFile(first) == firstContents);
        std::cout << "case: a torn append's tail is cut off before the next append OK\n";

        // Issue #27: restore() says why it failed, and a write that fails
        // is not reported as a backup that could not be read. Undo on a
        // nearly full stick used to make its pre-restore copy, run out of
        // space putting the files back, and tell the user the backup was
        // unreadable while the archive was intact. The space a restore
        // needs -- what comes back plus what is there now -- is known
        // before anything is written, so a stick without it is refused
        // up front; the arithmetic is checked here, the refusal needs a
        // full stick (the release rig's F4).
        {
            fs::path spaceRoot = root / "space";
            fs::path big = spaceRoot / "m.db";
            fs::path small = spaceRoot / "export.pdb";
            const std::string bigContents = seabass::testing::incompressible(64 * 1024, 3);
            writeFile(big, bigContents);
            writeFile(small, std::string(1000, 'p'));
            FilesystemBackupStore spaceStore(pathToUtf8(spaceRoot / "Seabass" / "backups"));
            auto record = spaceStore.backup({pathToUtf8(big), pathToUtf8(small)}, "sync");
            writeFile(big, "ten bytes!");
            writeFile(small, std::string(20, 'q'));
            // The peak's upper bound: the copy of what is there now (30
            // bytes), one temporary the size of the largest entry, the
            // clusters both files grow by, at most with 512 bytes each: 127
            // for the one, 1 for the other. And the margin: seven clusters
            // of 128 KB, 1 KB a file.
            assert(*spaceStore.restoreSpaceNeeded(record.id)
                       == (10 + 20) + 64 * 1024 + (127 + 1) * 512 + 7 * 128 * 1024 + 2 * 1024
                   && "what the restore can need at its peak");

            // The files that come back are bigger than the write limit,
            // the copy of what is there now is not: the pre-restore record
            // is made, the write back fails, and the reason says so and
            // names the file. What was there stays whole.
            const auto xfszHere = signal(SIGXFSZ, SIG_IGN);
            limitWritesTo(8 * 1024);
            const bool restored = spaceStore.restore(record.id);
            liftTheLimit();
            signal(SIGXFSZ, xfszHere);
            assert(!restored);
            std::cout << "  restore refused as arranged: " << spaceStore.lastRestoreError() << '\n';
            assert(spaceStore.lastRestoreError().find("could not write") != std::string::npos);
            assert(spaceStore.lastRestoreError().find("m.db") != std::string::npos);
            assert(readFile(big) == "ten bytes!" && "a failed write leaves the file as it was");
            assert(spaceStore.list().size() == 1
                   && "the pre-restore copy is removed again: nothing was overwritten, so it protects nothing");
            assert(spaceStore.restore(record.id) && readFile(big) == bigContents && "with room again it restores");

            // A damaged archive reads as damaged, not as a write problem --
            // and is refused before any pre-restore copy is made. Its end
            // record is what is damaged: trailing bytes alone are a torn
            // append, read around (backup_record_torn_append_test).
            const std::size_t recordsBefore = spaceStore.list().size();
            {
                const fs::path zip = pathFromUtf8(record.path) / "backup.zip";
                std::string bytes = readFile(zip);
                bytes[bytes.size() - 22] = static_cast<char>(bytes[bytes.size() - 22] ^ 0x5a);
                writeFile(zip, bytes);
            }
            assert(!spaceStore.restore(record.id));
            assert(spaceStore.lastRestoreError().find("damaged") != std::string::npos);
            assert(spaceStore.list().size() == recordsBefore && "a refused restore makes no pre-restore copy");
            std::cout << "case: a restore says whether the backup or the stick was the problem OK\n";
        }
    }
#endif

    // A manifest that is there and cannot be read does not make its record
    // Automatic. It used to: the reader stopped at a failed open (or, on
    // macOS, at a read libc++ reports as a clean end of file) and left
    // the origin unset, which list() fills with Automatic, so prune()
    // deleted a backup the user had made. Made unreadable here by taking
    // the read permission off the manifest. POSIX only, and not as root.
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        fs::path stick = root / "unreadable-manifest";
        fs::path a = stick / "PIONEER" / "export.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(a, "one");
        auto mine = store.backup({pathToUtf8(a)}, "before-gig", BackupOrigin::UserRequested);
        writeFile(a, "two");
        auto auto1 = store.backup({pathToUtf8(a)}, "sync");
        const fs::path manifest = pathFromUtf8(mine.path) / ".manifest";
        assert(fs::is_regular_file(manifest) && "the precondition: the record's manifest is where this test looks");
        fs::permissions(manifest, fs::perms::none, fs::perm_options::replace);
        const bool permissionsBind = !std::ifstream(manifest).is_open();
        const auto pruned = store.prune(0);
        std::error_code restoreEc;  // the record may be gone, which the asserts below say better
        fs::permissions(manifest, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace,
                        restoreEc);
        assert(permissionsBind && "the precondition: the manifest really could not be opened");
        assert(fs::exists(pathFromUtf8(mine.path)) && "a record whose owner cannot be read is never pruned");
        assert(!fs::exists(pathFromUtf8(auto1.path)) && "while the readable automatic one still is");
        assert(pruned.removed == 1);
        std::cout << "case: a record with an unreadable manifest is never taken for automatic OK\n";
    }
#endif

    // A record can hold a file as absent: the save created it, and the
    // restore removes it. Beside a copied file, and alone, in an empty
    // archive. A file that is there is refused as absent: noted, its
    // restore would delete what the stick held before the save.
    {
        fs::path stick = root / "absent";
        fs::path kept = stick / "PIONEER" / "export.pdb";
        fs::path created = stick / "Seabass" / "rekordbox-baseline.tsv.gz";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(kept, "before");
        auto both = store.backup({pathToUtf8(kept)}, "sync");
        store.recordAbsent(both.id, {pathToUtf8(created)});
        auto alone = store.backup({}, "baseline");
        store.recordAbsent(alone.id, {pathToUtf8(created)});
        bool refused = false;
        try {
            store.recordAbsent(alone.id, {pathToUtf8(kept)});
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused && "a file that is there is not recorded as absent");
        assert(store.isRestorable(alone.id) && "a record holding only an absent file is restorable");
        for (const auto &record : store.list()) {
            if (record.id == both.id) {
                assert(record.filePaths.size() == 1 && record.absentPaths.size() == 1);
                assert(record.absentPaths[0] == pathToUtf8(fs::absolute(created)));
            }
        }

        writeFile(kept, "after");
        writeFile(created, "made by the save");
        assert(store.restore(both.id));
        assert(readFile(kept) == "before");
        assert(!fs::exists(created) && "the file the save created is gone");

        writeFile(created, "made again");
        assert(store.restore(alone.id));
        assert(!fs::exists(created));
        // And restoring with the file already gone is no failure.
        assert(store.restore(alone.id));
        std::cout << "case: a record holds a file as absent and its restore removes it OK\n";
    }

    // A restore that loses the stick while it removes a file the save
    // created does not count that file as removed: removeEntry() answers
    // "gone" for a file it never found, and the file is still on the
    // stick (#297). The restore fails, the record stays on offer, and a
    // second restore with the stick back removes the file. The library
    // folder is moved away just before the removal, as a pull would.
    {
        fs::path stick = root / "pulled-mid-removal";
        fs::path library = stick / "PIONEER" / "rekordbox";
        fs::path kept = library / "export.pdb";
        fs::path created = library / "made-by-the-save.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(kept, "before");
        auto record = store.backup({pathToUtf8(kept)}, "sync");
        store.recordAbsent(record.id, {pathToUtf8(created)});
        writeFile(kept, "after");
        writeFile(created, "made by the save");

        const PulledStick pulled{stick / "PIONEER", pathFromUtf8(record.path) / ".manifest", root / "pulled-mid-removal-away"};
        FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &target) {
            if (target == pathToUtf8(created)) {
                pulled.pull();
            }
        });
        assert(!store.restore(record.id) && "a removal on a stick that went is not a completed restore");
        assert(store.lastRestoreError().find("the stick was taken out") != std::string::npos
               && "the reason says the stick was taken out");
        FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        assert(fs::exists(pulled.away / "PIONEER" / "rekordbox" / "made-by-the-save.pdb")
               && "the file the save created is still there, in the moved-away folder");
        assert(readFile(pulled.away / "PIONEER" / "rekordbox" / "export.pdb") == "before" && "the file to put back was put back");

        // The stick is back: a second restore removes the file.
        pulled.putBack();
        assert(store.isRestorable(record.id) && "the record stays on offer");
        assert(store.restore(record.id));
        assert(readFile(kept) == "before");
        assert(!fs::exists(created) && "the second restore removed the file");
        std::cout << "case: a restore that loses the stick mid-removal fails and stays on offer OK\n";
    }

    // The look that tells a pulled stick from a real removal is the
    // record itself, not the file's own folder: a save that created a new
    // ANLZ folder, which an earlier exact restore removed again, must not
    // make every later Undo of its record fail with "the stick was taken
    // out" and stay on offer for ever. The file is gone with its folder,
    // the stick is there, so the restore succeeds and counts the file as
    // removed. The same when the save created the whole library folder
    // (Create Engine Library) and somebody has deleted it since.
    {
        fs::path stick = root / "own-folder-gone";
        fs::path library = stick / "PIONEER";
        fs::path kept = library / "rekordbox" / "export.pdb";
        fs::path createdFolder = library / "USBANLZ" / "new-folder";
        fs::path created = createdFolder / "track.DAT";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(kept, "before");
        auto record = store.backup({pathToUtf8(kept)}, "sync");
        store.recordAbsent(record.id, {pathToUtf8(created)});
        writeFile(kept, "after");
        writeFile(created, "made by the save");
        // An earlier restore removed the folder the save created, file and
        // all; the library folder stays.
        fs::remove_all(createdFolder);
        assert(store.restore(record.id)
               && "a file gone with its own folder on a stick that is there counts as removed");
        assert(readFile(kept) == "before" && "the file to put back was put back");
        assert(!fs::exists(created) && "the file the save created is gone");

        const fs::path engine = stick / "Engine Library";
        const fs::path catalog = engine / "Database2" / "m.db";
        auto creation = store.backup({pathToUtf8(kept)}, "create engine library");
        store.recordAbsent(creation.id, {pathToUtf8(catalog)});
        writeFile(catalog, "made by the save");
        fs::remove_all(engine);
        assert(store.restore(creation.id) && "a library folder deleted since is no pulled stick");
        assert(store.lastRestoreError().empty());
        assert(!fs::exists(engine) && "the restore does not make the folder again");
        assert(store.isRestorable(creation.id) && "the record is still a good one");
        std::cout << "case: a file gone with its own folder or its whole library folder counts as removed OK\n";
    }

    // A file the save created off the stick, recorded at its absolute path.
    // Gone with its own folder, it counts as removed. With the stick pulled
    // while it is removed, the restore is unfinished, but the file was
    // never on the stick and the reason must not say it still is.
    {
        fs::path stick = root / "off-stick";
        fs::path kept = stick / "PIONEER" / "rekordbox" / "export.pdb";
        fs::path created = root / "off-stick-local" / "made-by-the-save.txt";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(kept, "before");
        auto record = store.backup({pathToUtf8(kept)}, "sync");
        store.recordAbsent(record.id, {pathToUtf8(created)});
        writeFile(created, "made by the save");
        fs::remove_all(created.parent_path());
        assert(store.restore(record.id) && "an off-stick file gone with its folder counts as removed");

        writeFile(created, "made by the save");
        const PulledStick pulled{stick / "PIONEER", pathFromUtf8(record.path) / ".manifest", root / "off-stick-away"};
        FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
            if (target == pathToUtf8(created)) {
                pulled.pull();
            }
        });
        assert(!store.restore(record.id) && "a restore that lost the stick is not complete");
        FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
        assert(!fs::exists(created) && "the off-stick file was removed");
        assert(store.lastRestoreError().find("the stick was taken out") != std::string::npos);
        assert(store.lastRestoreError().find("still on it") == std::string::npos
               && "the reason does not put an off-stick file on the stick");
        pulled.putBack();
        assert(store.restore(record.id) && "with the stick back the restore completes");
        std::cout << "case: a file off the stick, gone with its folder or removed as the stick goes OK\n";
    }

    // The check after the removal: the library folder is taken away in the
    // gap between the look that finds the file the save created and the
    // removeEntry() that removes it. removeEntry() then answers "gone" for
    // a file that is still on the stick, and only the look at the
    // record after the removal catches it (#297). The hook fires in that
    // gap.
    {
        fs::path stick = root / "pulled-in-the-gap";
        fs::path library = stick / "PIONEER" / "rekordbox";
        fs::path kept = library / "export.pdb";
        fs::path created = library / "made-by-the-save.pdb";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(kept, "before");
        auto record = store.backup({pathToUtf8(kept)}, "sync");
        store.recordAbsent(record.id, {pathToUtf8(created)});
        writeFile(kept, "after");
        writeFile(created, "made by the save");

        const PulledStick pulled{stick / "PIONEER", pathFromUtf8(record.path) / ".manifest", root / "pulled-in-the-gap-away"};
        FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
            if (target == pathToUtf8(created)) {
                pulled.pull();
            }
        });
        assert(!store.restore(record.id) && "a removal after the library folder went does not count");
        assert(store.lastRestoreError().find("the stick was taken out") != std::string::npos
               && "the reason says the stick was taken out");
        FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
        assert(fs::exists(pulled.away / "PIONEER" / "rekordbox" / "made-by-the-save.pdb")
               && "the file the save created is still there, in the moved-away folder");
        // The stick is back: a second restore removes the file.
        pulled.putBack();
        assert(store.isRestorable(record.id) && "the record stays on offer");
        assert(store.restore(record.id));
        assert(readFile(kept) == "before");
        assert(!fs::exists(created) && "the second restore removed the file");
        std::cout << "case: a restore that loses the library folder between the look and the removal fails OK\n";
    }

    // The same for a sidecar beside a restored database: a stick pulled
    // mid-removal leaves the -wal on it, and its frames would be replayed
    // over the restored file on the next open (#297).
    {
        fs::path stick = root / "pulled-mid-sidecar";
        fs::path library = stick / "PIONEER" / "rekordbox";
        fs::path database = library / "rekordbox.db";
        fs::path sidecar = library / "rekordbox.db-wal";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(database, "before");
        auto record = store.backup({pathToUtf8(database)}, "sync");
        writeFile(database, "after");
        writeFile(sidecar, "frames of the abandoned state");

        const PulledStick pulled{stick / "PIONEER", pathFromUtf8(record.path) / ".manifest", root / "pulled-mid-sidecar-away"};
        FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &target) {
            if (target == pathToUtf8(sidecar)) {
                pulled.pull();
            }
        });
        assert(!store.restore(record.id) && "a sidecar on a stick that went is not removed");
        assert(store.lastRestoreError().find("the stick was taken out") != std::string::npos
               && "the reason says the stick was taken out");
        FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        // Its frames went before the restored bytes took the database's
        // name (settled, or here set aside, as SQLite cannot open these
        // bytes): nothing on the stick would be replayed over it (#413).
        assert(!fs::exists(pulled.away / "PIONEER" / "rekordbox" / "rekordbox.db-wal")
               && !fs::exists(pulled.away / "PIONEER" / "rekordbox" / "rekordbox.db-wal.seabass-aside")
               && "no frames are left beside the restored database");
        pulled.putBack();
        assert(store.isRestorable(record.id) && "the record stays on offer");
        assert(store.restore(record.id));
        assert(readFile(database) == "before");
        assert(!fs::exists(sidecar) && "the second restore removed the sidecar");
        std::cout << "case: a restore that loses the stick mid-sidecar-removal fails and stays on offer OK\n";
    }

    // A file set aside for a new one under its name (#362): the record
    // holds the name as moved from and as absent. The restore removes the
    // new file and gives the old one its name back, unread. Restoring the
    // copy that restore kept would write over the old one: refused.
    {
        const fs::path stick = root / "aside";
        const fs::path file = stick / "PIONEER" / "ANLZ0000.DAT";
        const fs::path aside = stick / "PIONEER" / "ANLZ0000.DAT.unreadable";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(file, "old one");
        const auto record = store.backup({}, "aside");
        store.recordMoved(record.id, pathToUtf8(file), pathToUtf8(aside), 7);
        fs::rename(file, aside);
        store.recordAbsent(record.id, {pathToUtf8(file)});
        writeFile(file, "the new one");
        const bool put = store.restore(record.id);
        if (!put || readFile(file) != "old one" || fs::exists(aside)) {
            std::cerr << "FAILED: a file set aside goes back: " << store.lastRestoreError() << std::endl;
            return 1;
        }
        const auto kept = store.lastPreRestoreId();
        if (!kept || store.restore(*kept) || readFile(file) != "old one" || fs::exists(aside)
            || store.lastRestoreError().find("run Analyse again for its track") == std::string::npos) {
            std::cerr << "FAILED: its way back is refused: " << store.lastRestoreError() << std::endl;
            return 1;
        }
        std::cout << "case: a file set aside for a new one goes back OK\n";
    }

    // The one set aside was deleted since: the new file is all there is of
    // it, so the restore leaves it, does the rest, and says so in the log.
    {
        const fs::path stick = root / "aside-gone";
        const fs::path file = stick / "PIONEER" / "ANLZ0000.DAT";
        const fs::path aside = stick / "PIONEER" / "ANLZ0000.DAT.unreadable";
        const fs::path other = stick / "PIONEER" / "ANLZ0000.EXT";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        std::string logged;
        store.setArchiveRepairLog([&](const std::string &note) { logged += note; });
        writeFile(other, "before");
        const auto record = store.backup({pathToUtf8(other)}, "aside");
        writeFile(other, "after");
        store.recordMoved(record.id, pathToUtf8(file), pathToUtf8(aside), 7);
        store.recordAbsent(record.id, {pathToUtf8(file)});
        writeFile(file, "the new one");
        if (!store.restore(record.id) || !fs::exists(file) || readFile(file) != "the new one" || readFile(other) != "before"
            || logged.find("is kept") == std::string::npos) {
            std::cerr << "FAILED: a file set aside and gone: " << store.lastRestoreError() << logged << std::endl;
            return 1;
        }
        std::cout << "case: a file set aside and deleted since keeps its new one OK\n";
    }

    // A record can hold a file as moved (#103): a note, not a copy, and
    // the restore moves it back. A move noted and never made is nothing
    // to do; a file at both ends, or at neither, refuses the restore; and
    // the restore notes its own move the other way round, so it can be
    // undone.
    {
        fs::path stick = root / "moved";
        fs::path from = stick / "Contents" / "New" / "Track.mp3";
        fs::path to = stick / "Contents" / "Old" / "Track.mp3";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(from, "audio");
        auto record = store.backup({}, "moved-files");
        store.recordMoved(record.id, pathToUtf8(from), pathToUtf8(to), 5);
        assert(store.isRestorable(record.id) && "a record holding only a move is restorable");
        bool listed = false;
        for (const auto &r : store.list()) {
            if (r.id == record.id) {
                listed = true;
                assert(r.filePaths.empty() && r.absentPaths.empty() && r.movedPaths.size() == 1);
                assert(r.movedPaths[0].first == pathToUtf8(fs::absolute(from)));
                assert(r.movedPaths[0].second == pathToUtf8(fs::absolute(to)));
            }
        }
        assert(listed);
        assert(fs::file_size(pathFromUtf8(record.path) / "backup.zip") < 1024 && "a note, not a copy of the audio");
        bool refused = false;
        try {
            store.recordMoved(record.id, "", pathToUtf8(to), 5);
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused && "a move needs both paths");

        // Noted and never made: nothing to do, and no failure.
        assert(store.restore(record.id));
        assert(fs::exists(from) && !fs::exists(to));
        // And a restore that moves nothing keeps no pre-restore record:
        // it would be an empty record nothing ever removes.
        assert(!store.lastPreRestoreId().has_value() && "nothing moved, so no pre-restore record");
        for (const auto &r : store.list()) {
            assert(r.label != "pre-restore" && "and none left on the stick");
        }

        // Made: moved back, and the restore's own record says the reverse.
        fs::create_directories(to.parent_path());
        fs::rename(from, to);
        assert(store.restore(record.id));
        assert(fs::exists(from) && !fs::exists(to) && "the file is back where it was");
        assert(readFile(from) == "audio");
        assert(store.lastPreRestoreId().has_value());
        bool reverse = false;
        for (const auto &r : store.list()) {
            if (r.id == *store.lastPreRestoreId()) {
                reverse = r.movedPaths.size() == 1 && r.movedPaths[0].first == pathToUtf8(fs::absolute(to))
                    && r.movedPaths[0].second == pathToUtf8(fs::absolute(from));
            }
        }
        assert(reverse && "the pre-restore record moves it forward again");
        const std::string pre = *store.lastPreRestoreId();
        if (!store.restore(pre)) {
            std::cerr << "restoring the pre-restore record failed: " << store.lastRestoreError() << "\n";
            assert(false);
        }
        assert(fs::exists(to) && !fs::exists(from));

        // At both ends: which is the file cannot be told, so nothing moves.
        writeFile(from, "another");
        assert(!store.restore(record.id));
        assert(store.lastRestoreError().find("both there") != std::string::npos);
        assert(readFile(from) == "another" && readFile(to) == "audio");
        // At neither: gone, and said so.
        fs::remove(from);
        fs::remove(to);
        assert(!store.restore(record.id));
        assert(store.lastRestoreError().find("is gone") != std::string::npos);
        std::cout << "case: a record holds a file as moved and its restore moves it back OK\n";
    }

    // Which libraries named the place before a move (#645) is kept beside the
    // manifest, whose lines stay as every Seabass that knows moves reads them.
    // It comes back with the record, and a record without it restores.
    {
        const fs::path stick = root / "moved-named";
        const fs::path from = stick / "Contents" / "New" / "Track.mp3";
        const fs::path to = stick / "Contents" / "Old" / "Track.mp3";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(to, "audio");
        const auto plain = store.backup({}, "moved-files");
        store.recordMoved(plain.id, pathToUtf8(from), pathToUtf8(to), 5);
        const auto named = store.backup({}, "moved-files");
        store.recordMoved(named.id, pathToUtf8(from), pathToUtf8(to), 5,
                          {{"rekordbox", seabass::application::LibraryNamingPlace::Database{12345, 1700000000}}, {"engine", std::nullopt}});
        assert(readFile(pathFromUtf8(plain.path) / ".manifest") == readFile(pathFromUtf8(named.path) / ".manifest")
               && "nothing in the manifest that an earlier Seabass doesn't know");
        bool readBack = false;
        for (const auto &r : store.list()) {
            if (r.id == plain.id) {
                assert(r.namedBeforeMove.empty());
            } else if (r.id == named.id) {
                assert(r.movedPaths.size() == 1);
                const auto &libraries = r.namedBeforeMove.at(r.movedPaths[0].second);
                readBack = libraries.size() == 2 && libraries[0].library == "rekordbox" && libraries[0].database
                    && libraries[0].database->size == 12345 && libraries[0].database->modifiedUnix == 1700000000
                    && libraries[1].library == "engine" && !libraries[1].database;
            }
        }
        assert(readBack);

        // There, but it can't be read: not taken for a record without one,
        // and no later move writes it anew without the lines it has.
        const fs::path note = pathFromUtf8(named.path) / ".named-before";
        const std::string lines = readFile(note);
        const std::string manifest = readFile(pathFromUtf8(named.path) / ".manifest");
        const fs::path otherFrom = stick / "Contents" / "New" / "Other.mp3";
        const fs::path otherTo = stick / "Contents" / "Old" / "Other.mp3";
        {
            const seabass::testing::ReadStops stops(note, 3);
            bool unread = false;
            for (const auto &r : store.list()) {
                if (r.id == named.id) {
                    unread = r.namedBeforeUnread && r.namedBeforeMove.size() == 1 && r.namedBeforeMove.begin()->second.empty();
                }
            }
            assert(unread);
            std::string said;
            try {
                store.recordMoved(named.id, pathToUtf8(otherFrom), pathToUtf8(otherTo), 5, {{"engine", std::nullopt}});
            } catch (const std::runtime_error &e) {
                said = e.what();
            }
            assert(said.find("could not read the note of the songs") != std::string::npos
                   && said.find("then save again") != std::string::npos);
        }
        assert(readFile(note) == lines && readFile(pathFromUtf8(named.path) / ".manifest") == manifest);

        // Left where the save moved it, when told to.
        store.setLeaveOnStick({seabass::application::normalizedPathKey(pathToUtf8(fs::absolute(to)))});
        assert(store.restore(named.id) && fs::exists(to) && !fs::exists(from));
        store.setLeaveOnStick({});
        assert(store.restore(named.id) && fs::exists(from) && !fs::exists(to));
        fs::rename(from, to);
        assert(store.restore(plain.id) && fs::exists(from) && !fs::exists(to));
        std::cout << "case: the libraries that named a moved file's place are kept beside the manifest OK\n";
    }

    // A note of a move holds the file's size (#103 review), and a restore
    // refuses to move away a file of another size: another file has been
    // put there since. A note written before sizes were (no size on the
    // line) is still read, and moves the file back as it always did:
    // records already on sticks stay restorable.
    {
        fs::path stick = root / "moved-size";
        fs::path from = stick / "Contents" / "New" / "Track.mp3";
        fs::path to = stick / "Contents" / "Old" / "Track.mp3";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(to, "audio");  // moved already, as the save left it
        auto record = store.backup({}, "moved-files");
        store.recordMoved(record.id, pathToUtf8(from), pathToUtf8(to), 5);
        const fs::path manifest = pathFromUtf8(record.path) / ".manifest";
        const std::string withSize = readFile(manifest);
        assert(withSize.size() > 3 && withSize.compare(withSize.size() - 3, 3, "\t5\n") == 0
               && "the size is on the MOVED line");
        assert(withSize.rfind("MANIFEST-VERSION\t5\n", 0) == 0 && "a record with a move says so in its version");

        writeFile(to, "another file, longer");
        assert(!store.restore(record.id) && "another size is not the file the save moved");
        assert(store.lastRestoreError().find("bytes") != std::string::npos);
        assert(readFile(to) == "another file, longer" && !fs::exists(from) && "and it stays where it is");
        assert(!store.lastPreRestoreId().has_value() && "nothing moved, so no pre-restore record kept");

        // With the person's yes to that very file it goes back as it is
        // now (#418), never over a file that has its old name: there from
        // the start, or put there while the restore runs.
        store.setMoveBackChanged({seabass::application::normalizedPathKey(pathToUtf8(from))});
        assert(!store.restore(record.id) && "a yes to another file is none to this one");
        store.setMoveBackChanged({seabass::application::normalizedPathKey(pathToUtf8(fs::absolute(to)))});
        writeFile(from, "in the old place");
        assert(!store.restore(record.id) && readFile(from) == "in the old place" && readFile(to) == "another file, longer");
        fs::remove(from);
        FilesystemBackupStore::setBeforeRestoreMoveForTesting(
            [&](const std::string &, std::size_t) { writeFile(from, "in the old place"); });
        assert(!store.restore(record.id) && readFile(from) == "in the old place" && readFile(to) == "another file, longer");
        FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
        fs::remove(from);
        assert(store.restore(record.id) && "with the yes, another size moves back");
        assert(readFile(from) == "another file, longer" && !fs::exists(to));
        assert(store.lastRestoreMoves().size() == 1 && store.lastRestoreMoves()[0].sizeBytes == 20);
        store.setMoveBackChanged({});
        fs::create_directories(to.parent_path());
        fs::rename(from, to);

        writeFile(to, "audio");
        assert(store.restore(record.id) && "the same size moves back");
        assert(readFile(from) == "audio" && !fs::exists(to));

        // The old form, as #103's development wrote it: version 4, and
        // the same line without its size.
        std::string oldForm = withSize;
        oldForm.replace(oldForm.rfind("\t5\n"), 3, "\n");  // the MOVED line's size, the last line
        oldForm.replace(0, std::string("MANIFEST-VERSION\t5").size(), "MANIFEST-VERSION\t4");
        assert(oldForm.rfind("MANIFEST-VERSION\t4\n", 0) == 0);
        writeFile(manifest, oldForm);
        fs::create_directories(to.parent_path());
        fs::rename(from, to);
        writeFile(to, "another file, longer");
        assert(store.isRestorable(record.id) && "an old record is still restorable");
        if (!store.restore(record.id)) {
            std::cerr << "an old-form note: " << store.lastRestoreError() << "\n";
            assert(false);
        }
        assert(readFile(from) == "another file, longer" && !fs::exists(to) && "moved back as before sizes");
        std::cout << "case: a move note holds the size, and an old note without one still restores OK\n";
    }

    // The manifest's version says whether the record notes moves (#103):
    // Seabass 1.0.x refuses a version it does not know before it writes
    // anything, where it would misread a MOVED line as a file named
    // "MOVED". Only such a record carries 5; every other one is written
    // exactly as before, at 4, so 1.0.x can still restore it. And the
    // version follows the content in every state a crash can leave: a
    // record made for a move holds no move (and 4) until the note lands
    // with its 5 in the same write, and keeps 5 when files join it.
    {
        fs::path stick = root / "manifest-version";
        fs::path file = stick / "PIONEER" / "rekordbox" / "export.pdb";
        fs::path gone = stick / "PIONEER" / "rekordbox" / "new.db";
        fs::path from = stick / "Contents" / "New" / "Track.mp3";
        fs::path to = stick / "Contents" / "Old" / "Track.mp3";
        writeFile(file, "library");
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));

        // Without moves: exactly the lines a 4 record has always had.
        auto plain = store.backup({pathToUtf8(file)}, "sync");
        store.recordAbsent(plain.id, {pathToUtf8(gone)});
        const std::string text = readFile(pathFromUtf8(plain.path) / ".manifest");
        std::vector<std::string> lines;
        for (size_t at = 0; at < text.size();) {
            const size_t end = text.find('\n', at);
            assert(end != std::string::npos && "every line ends in a newline");
            lines.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        if (lines.size() != 4) {
            std::cerr << text;
        }
        assert(lines.size() == 4);
        assert(lines[0] == "MANIFEST-VERSION\t4");
        assert(lines[1] == "ORIGIN\tautomatic");
        const std::string entrySuffix = "\tPIONEER/rekordbox/export.pdb";
        assert(lines[2].size() > entrySuffix.size()
               && lines[2].compare(lines[2].size() - entrySuffix.size(), entrySuffix.size(), entrySuffix) == 0
               && lines[2].find("MOVED") == std::string::npos);
        assert(lines[3] == "ABSENT\tPIONEER/rekordbox/new.db");

        // A record made for a move: 4 until the note, 5 with it, 5 after.
        writeFile(to, "audio");
        auto moved = store.backup({}, "moved-files");
        const fs::path manifest = pathFromUtf8(moved.path) / ".manifest";
        assert(readFile(manifest).rfind("MANIFEST-VERSION\t4\n", 0) == 0 && "no move noted yet");
        assert(readFile(manifest).find("MOVED") == std::string::npos);
        store.recordMoved(moved.id, pathToUtf8(from), pathToUtf8(to), 5);
        assert(readFile(manifest).rfind("MANIFEST-VERSION\t5\n", 0) == 0);
        store.addToArchive(moved.id, {pathToUtf8(file)});
        assert(readFile(manifest).rfind("MANIFEST-VERSION\t5\n", 0) == 0 && "and keeps it when files join");
        // Round trip: listed with its move and its file, restorable.
        bool listed = false;
        for (const auto &r : store.list()) {
            if (r.id == moved.id) {
                listed = r.movedPaths.size() == 1 && r.filePaths.size() == 1;
            }
        }
        assert(listed);
        assert(store.isRestorable(moved.id));
        writeFile(file, "changed since");
        if (!store.restore(moved.id)) {
            std::cerr << "restoring a version 5 record: " << store.lastRestoreError() << "\n";
            assert(false);
        }
        assert(readFile(file) == "library" && readFile(from) == "audio" && !fs::exists(to));
        // A version this build does not know is refused, as before.
        std::string unknown = readFile(manifest);
        unknown.replace(0, std::string("MANIFEST-VERSION\t5").size(), "MANIFEST-VERSION\t6");
        writeFile(manifest, unknown);
        assert(!store.isRestorable(moved.id) && !store.restore(moved.id));
        std::cout << "case: a record with moves is version 5, one without is the 4 it always was OK\n";
    }

    // A link inside a backup record is taken as a name, never followed:
    // removing, releasing and pruning records must leave what the link
    // points at (#186).
    if (seabass::testing::diskHoldsNoLinks(root)) {
        std::cout << "case 24 (a link inside a record) NOT CHECKED here: this disk holds no links\n";
    } else {
        fs::remove_all(backupsDir);
        const fs::path outside = backupsDir.parent_path() / "outside-of-the-records";
        fs::remove_all(outside);
        fs::create_directories(outside / "sub");
        writeFile(outside / "kept.txt", "kept");
        writeFile(outside / "sub" / "kept-too.txt", "kept too");
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        const auto one = store.backup({pathToUtf8(targetFile)}, "one");
        const auto two = store.backup({pathToUtf8(targetFile)}, "two");
        const auto three = store.backup({pathToUtf8(targetFile)}, "three");
        bool linked = true;
        for (const auto *record : {&one, &two, &three}) {
            linked = linked && seabass::testing::linkFolder(outside, pathFromUtf8(record->path) / "to-outside").empty();
        }
        bool kept = false;
        if (linked) {
            const bool removedOne = store.remove(one.id);
            store.releaseAutomaticBackups(1, {}, nullptr);
            const auto pruned = store.prune(0);
            kept = removedOne && pruned.failed == 0 && store.list().empty()
                   && readFile(outside / "kept.txt") == "kept" && readFile(outside / "sub" / "kept-too.txt") == "kept too";
        }
        assert(linked && "the test needs a folder link");
        assert(kept && "a link inside a record is removed as a name, and what it points at stays");
        fs::remove_all(outside);
        std::cout << "case 24 (a link inside a record is removed as a name by remove, release and prune) OK\n";
    }

    // A record id is a name inside the store, never a way out of it: with
    // "door" a link in the store's folder, remove("door/victim") would
    // delete victim in the folder door leads to, and "../x" a folder beside
    // the store. And a store folder the user made a link (moved elsewhere,
    // linked back) still prunes, releases and removes; refusing that would
    // make every prune quietly free nothing (#186).
    if (seabass::testing::diskHoldsNoLinks(root)) {
        std::cout << "case 25 (a record id through a link, and a store that is a link) NOT CHECKED here: this disk holds no links\n";
    } else {
        fs::remove_all(backupsDir);
        fs::create_directories(backupsDir);
        const fs::path outside = root / "outside-of-the-store";
        fs::remove_all(outside);
        writeFile(outside / "victim" / "kept.txt", "kept");
        writeFile(backupsDir.parent_path() / "beside" / "kept.txt", "kept beside");
        const bool linked = seabass::testing::linkFolder(outside, backupsDir / "door").empty();
        assert(linked && "the test needs a folder link");
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        const bool removedThroughLink = store.remove("door/victim");
        const bool removedBeside = store.remove("../beside");
        assert(!removedThroughLink && "a record id reaching through a link is refused");
        assert(!removedBeside && "a record id leading out of the store is refused");
        assert(readFile(outside / "victim" / "kept.txt") == "kept");
        assert(readFile(backupsDir.parent_path() / "beside" / "kept.txt") == "kept beside");
        fs::remove(backupsDir / "door");
        fs::remove_all(outside);
        fs::remove_all(backupsDir.parent_path() / "beside");

        // The store's folder itself a link.
        fs::remove_all(backupsDir);
        const fs::path moved = root / "backups-moved-elsewhere";
        fs::remove_all(moved);
        fs::create_directories(moved);
        assert(seabass::testing::linkFolder(moved, backupsDir).empty());
        {
            FilesystemBackupStore linkedStore(pathToUtf8(backupsDir));
            const auto one = linkedStore.backup({pathToUtf8(targetFile)}, "one");
            const auto two = linkedStore.backup({pathToUtf8(targetFile)}, "two");
            const auto three = linkedStore.backup({pathToUtf8(targetFile)}, "three");
            const auto four = linkedStore.backup({pathToUtf8(targetFile)}, "four");
            assert(linkedStore.list().size() == 4);
            // An empty id names the store's own folder, not a record in it.
            assert(!linkedStore.remove(""));
            assert(!linkedStore.remove("."));
            assert(linkedStore.list().size() == 4);
            assert(linkedStore.remove(one.id));
            assert(linkedStore.releaseAutomaticBackups(1, {}, nullptr) > 0);
            const auto pruned = linkedStore.prune(1);
            assert(pruned.removed == 1 && pruned.failed == 0);
            // Which one is left depends on how the ids sort within one
            // second; that one is left, and only it, is what counts.
            const auto left = linkedStore.list();
            assert(left.size() == 1);
            std::size_t inTheRealFolder = 0;
            for (const auto &entry : fs::directory_iterator(moved)) {
                inTheRealFolder += entry.is_directory() ? 1 : 0;
            }
            assert(inTheRealFolder == 1);
            (void) two;
            (void) three;
            (void) four;
        }
        fs::remove(backupsDir);
        fs::remove_all(moved);
        std::cout << "case 25 (a record id through a link or out of the store is refused; a linked store folder "
                     "still removes) OK\n";
    }

    // Every function that takes a record id keeps it to one name in the
    // store, the way remove() does: "../x" must not write a description
    // beside the store, nor answer for, restore or add to a record in
    // another folder (#186).
    {
        fs::remove_all(backupsDir);
        const fs::path otherBase = backupsDir.parent_path() / "other-backups";
        fs::remove_all(otherBase);
        // A file of its own: m.db is gone by now.
        const fs::path ownFile = root / "case26.db";
        writeFile(ownFile, "case 26");
        FilesystemBackupStore other(pathToUtf8(otherBase));
        const auto foreign = other.backup({pathToUtf8(ownFile)}, "foreign");
        assert(other.isRestorable(foreign.id));
        const fs::path escape = backupsDir.parent_path() / "escape";
        fs::remove_all(escape);
        fs::create_directories(escape);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        store.backup({pathToUtf8(ownFile)}, "own");
        const std::string outward = "../other-backups/" + foreign.id;

        store.setDescription("../escape", "written outside the store");
        assert(!fs::exists(escape / ".description") && "setDescription stays inside the store");
        assert(!store.isRestorable(outward) && "a record in another folder is not this store's");
        assert(!store.restore(outward) && !store.lastRestoreError().empty());
        assert(!store.restoreSpaceNeeded(outward).has_value());
        bool added = true;
        try {
            store.addToArchive(outward, {pathToUtf8(ownFile)}, {});
        } catch (const std::exception &) {
            added = false;
        }
        assert(!added && "nothing is added to a record in another folder");
        for (const std::string &bad : {std::string(""), std::string("."), std::string(".."), std::string("a/b")}) {
            assert(!store.isRestorable(bad));
            assert(!store.remove(bad));
        }
        assert(store.list().size() == 1 && other.list().size() == 1);
        fs::remove_all(escape);
        fs::remove_all(otherBase);
        fs::remove(ownFile);
        std::cout << "case 26 (every function taking an id refuses one that leads out of the store) OK\n";
    }

    // mayRestoreAll() (#428): a later record is looked at as the restores
    // before it will leave the stick, and the check writes nothing.
    const auto goOn = [](std::size_t, std::size_t) { return true; };
    {
        const fs::path stick = root / "case27";
        const auto a = stick / "Contents" / "a.mp3";
        const auto b = stick / "Contents" / "b.mp3";
        const auto c = stick / "Contents" / "c.mp3";
        writeFile(c, "a song");
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        const std::string older = store.backup({}, "older").id;
        store.recordMoved(older, pathToUtf8(a), pathToUtf8(b), 6);
        const std::string newer = store.backup({}, "newer").id;
        store.recordMoved(newer, pathToUtf8(b), pathToUtf8(c), 6);

        const auto before = seabass::testing::wholeStick(stick);
        std::string refusedAt;
        assert(store.mayRestoreAll({newer, older}, goOn, &refusedAt) && "the newer one brings it to where the older looks");
        assert(!store.mayRestoreAll({older, newer}, goOn, &refusedAt) && refusedAt == older);
        assert(store.lastRestoreStuckMove().has_value());
        assert(seabass::testing::wholeStick(stick) == before && "the check writes nothing");
        assert(store.restore(newer) && store.restore(older));
        assert(readFile(a) == "a song" && !fs::exists(b) && !fs::exists(c));
        std::cout << "case 27 (a file moved by two saves: checked as the newer undo leaves it) OK\n";
    }
    {
        const fs::path stick = root / "case28";
        const auto name = stick / "PIONEER" / "ANLZ0000.DAT";
        const auto aside = stick / "PIONEER" / "ANLZ0000.DAT.unreadable";
        writeFile(aside, "the old one");
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        const std::string older = store.backup({}, "older").id;
        store.recordMoved(older, pathToUtf8(name), pathToUtf8(aside), 11);
        const std::string newer = store.backup({}, "newer").id;
        store.recordAbsent(newer, {pathToUtf8(name)});
        writeFile(name, "the new one, longer");

        const auto before = seabass::testing::wholeStick(stick);
        std::string refusedAt;
        assert(store.mayRestoreAll({newer, older}, goOn, &refusedAt) && "the newer one takes the new file away");
        assert(seabass::testing::wholeStick(stick) == before && "the check writes nothing");
        assert(store.restore(newer) && store.restore(older));
        assert(readFile(name) == "the old one" && !fs::exists(aside));
        std::cout << "case 28 (a place the newer undo empties is free for the older) OK\n";
    }
    // The room for both together, to the byte: per record the files there now,
    // the largest that comes back, the clusters they grow by, 896 KB and 1 KB a
    // file.
    // The first one's temporary file is gone by the second.
    {
        const fs::path stick = root / "case29";
        const auto file = stick / "Engine Library" / "Database2" / "m.db";
        FilesystemBackupStore store(pathToUtf8(stick / "Seabass" / "backups"));
        writeFile(file, std::string(3000, '1'));
        const std::string older = store.backup({pathToUtf8(file)}, "older").id;
        writeFile(file, std::string(1000, '2'));
        const std::string newer = store.backup({pathToUtf8(file)}, "newer").id;
        writeFile(file, std::string(5000, '3'));

        const std::uint64_t margin = (896 + 1) * 1024;
        // First 5000 bytes are copied and stay; then 1000 are, 3000 come
        // back in a temporary file, 4 clusters of 512 bytes more than there.
        const std::uint64_t both = (5000 + margin) + (1000 + 3000 + 4 * 512 + margin);
        const auto before = seabass::testing::wholeStick(stick);
        std::string refusedAt;
        FilesystemBackupStore::setRoomForTesting(both - 1);
        assert(!store.mayRestoreAll({newer, older}, goOn, &refusedAt));
        assert(store.lastRestoreShortOfRoom() && store.lastRestoreShortOfRoom()->needed == both);
        FilesystemBackupStore::setRoomForTesting(both);
        assert(store.mayRestoreAll({newer, older}, goOn, &refusedAt));
        FilesystemBackupStore::setRoomForTesting(std::nullopt);
        // Measured as every other write measures it. A volume that cannot
        // say how much is free is not a full one.
        using namespace seabass::infrastructure::backup;
        spaceMeterForTesting() = [](const fs::path &, std::error_code &) { return SpaceFigures{0}; };
        assert(!store.mayRestoreAll({newer, older}, goOn, &refusedAt) && store.lastRestoreShortOfRoom()->available == 0);
        spaceMeterForTesting() = [](const fs::path &, std::error_code &) -> std::optional<SpaceFigures> { return std::nullopt; };
        assert(store.mayRestoreAll({newer, older}, goOn, &refusedAt));
        spaceMeterForTesting() = {};
        assert(seabass::testing::wholeStick(stick) == before && "the check writes nothing");
        assert(store.restore(newer) && store.restore(older) && readFile(file) == std::string(3000, '1'));
        std::cout << "case 29 (the room for two restores together) OK\n";
    }

    // prune() and a save that did not finish (#429): the backups its note
    // names stay, and are counted. A note that does not read (here a folder
    // in its place, and a line cut short) may name any: nothing goes, not a
    // dead record either.
    {
        const fs::path file = seabass::testing::scratchRoot() / "seabass_prune_noted.txt";
        writeFile(file, "prune");
        fs::remove_all(backupsDir);
        FilesystemBackupStore store(pathToUtf8(backupsDir));
        std::vector<std::string> ids;
        for (int i = 0; i < 4; ++i) {
            ids.push_back(store.backup({pathToUtf8(file)}, "sync").id);
        }
        const fs::path dead = backupsDir / "20200101T000000-sync";
        writeFile(dead / "backup.zip", "died before its manifest");
        const fs::path note = interruptedSaveNote(pathToUtf8(backupsDir));
        for (const bool folder : {true, false}) {
            if (folder) {
                fs::create_directories(note);
            } else {
                writeFile(note, ids[0]);
            }
            const auto nothing = store.prune(0);
            assert(nothing.noteUnreadable && !nothing.noteReadFailed && nothing.removed == 0 && nothing.failed == 0 && nothing.keptForUndo == 0);
            assert(store.list().size() == 4 && fs::exists(dead));
            fs::remove_all(note);
        }
        assert(noteSaveInProgress(pathToUtf8(backupsDir), {ids[0], ids[2]}));
        const auto spared = store.prune(1);
        assert(!spared.noteUnreadable && spared.removed == 1 && spared.keptForUndo == 2 && spared.failed == 0);
        assert(store.isRestorable(ids[0]) && !store.isRestorable(ids[1]) && store.isRestorable(ids[2])
               && store.isRestorable(ids[3]));
        assert(!fs::exists(dead) && "a dead record goes as before");
        // Undone, its backups are old ones like any other.
        clearSaveInProgress(pathToUtf8(backupsDir));
        const auto later = store.prune(1);
        assert(later.removed == 2 && later.keptForUndo == 0 && store.list().size() == 1);
        fs::remove_all(backupsDir);
        fs::remove(file);
        std::cout << "case 30 (prune keeps the backups of a save that did not finish) OK\n";
    }

    // Case 31: a failed save's own put back (#472): the files that changed,
    // without asking for room or keeping a copy of what it replaces.
    {
        const fs::path root = seabass::testing::scratchRoot() / "seabass_put_back_changed";
        fs::remove_all(root);
        const fs::path backups = root / "Seabass" / "backups";
        const fs::path same = root / "same.txt";
        const fs::path written = root / "written.txt";
        const fs::path gone = root / "gone.txt";
        const fs::path made = root / "made.txt";
        const fs::path db = root / "m.db";
        const fs::path wal = root / "m.db-wal";
        writeFile(same, "same");
        writeFile(written, "before");
        writeFile(gone, "gone");
        writeFile(db, "database");
        writeFile(wal, "");
        FilesystemBackupStore store(pathToUtf8(backups), pathToUtf8(root));
        const std::string id = store.backup({pathToUtf8(same), pathToUtf8(written), pathToUtf8(gone), pathToUtf8(db),
                                             pathToUtf8(wal)}, "sync", {pathToUtf8(made)}).id;
        writeFile(written, "after!");  // as long as before
        writeFile(made, "made");
        fs::remove(gone);
        fs::remove(wal);
        std::set<std::string> touched;
        seabass::infrastructure::setDurableStepFailureForTests(
            [&](const std::string &path, seabass::infrastructure::DurableStep) {
                touched.insert(path);
                return 0;
            });
        FilesystemBackupStore::setRoomForTesting(0);
        const bool back = store.putBackChanged(id);
        FilesystemBackupStore::setRoomForTesting(std::nullopt);
        seabass::infrastructure::setDurableStepFailureForTests({});
        if (!back) {
            std::cerr << store.lastRestoreError() << "\n";
        }
        assert(back);
        assert(readFile(same) == "same" && readFile(written) == "before" && readFile(gone) == "gone" && !fs::exists(made));
        assert(readFile(db) == "database" && fs::exists(wal) && "a database whose -wal went goes back with it");
        assert(!touched.empty() && std::none_of(touched.begin(), touched.end(), [](const std::string &path) {
            return path.find("same.txt") != std::string::npos;
        }));
        assert(store.list().size() == 1 && !store.lastPreRestoreId());
        fs::remove_all(root);
        std::cout << "case 31 (what a failed save changed goes back, without more room) OK\n";
    }

    // The progress a restore reports for a file is said only when
    // everything about that file is done (#482): its time set back and,
    // for a database, the old -wal beside it removed. The caller flushes
    // the stick's log there; said earlier, a restored database lies
    // beside the old log for longer, and a pull then is #480's damage.
    {
        const auto toUnixSeconds = [](fs::file_time_type time) {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       seabass::infrastructure::toSystemClock(time).time_since_epoch())
                .count();
        };
        const fs::path dir = root / "progress";
        FilesystemBackupStore store(pathToUtf8(dir / "Seabass" / "backups"));
        const fs::path db = dir / "exportLibrary.db";
        const fs::path wal = dir / "exportLibrary.db-wal";
        writeFile(db, "generation 1");
        fs::last_write_time(db, seabass::infrastructure::toFileClock(
                                    std::chrono::system_clock::time_point{std::chrono::seconds(1'483'254'692)}));
        auto record = store.backup({pathToUtf8(db)}, "sync");
        writeFile(db, "generation 2");
        writeFile(wal, "frames from generation 2");
        std::size_t calls = 0;
        bool walGone = false;
        bool timeBack = false;
        store.setRestoreProgress([&](std::size_t done, std::size_t total) {
            ++calls;
            if (done == 1 && total == 1) {
                walGone = !fs::exists(wal);
                timeBack = toUnixSeconds(fs::last_write_time(db)) == 1'483'254'692;
            }
        });
        assert(store.restore(record.id));
        assert(readFile(db) == "generation 1");
        if (calls != 1 || !walGone || !timeBack) {
            std::cerr << "FAILED: restore progress said before the file was done: " << calls << " calls, old -wal "
                      << (walGone ? "gone" : "still there") << ", time " << (timeBack ? "back" : "not back") << '\n';
            return 1;
        }
        fs::remove_all(dir);
        std::cout << "case 32 (restore progress is said when the file is done, old -wal gone, time back) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
