// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rule that says that a save's backup may not fit on its stick.
//
// The interesting part is not the free-space read -- it is that the size
// of the backup is in the comparison. A single backup can be larger than
// any fixed threshold: RV2 carries 1992 tracks and 318 MB of analysis
// files, and a ten-thousand-track library is about 1.6 GB. A rule that
// only asked "is the stick low" would say yes on an empty 2 TB drive and
// no on a stick that cannot hold the backup at all.

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/backup/cluster_growth.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/system/available_memory.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::backup;
namespace fs = std::filesystem;

namespace
{

constexpr std::uint64_t Gb = 1024ull * 1024ull * 1024ull;
constexpr std::uint64_t Mb = 1024ull * 1024ull;

void writeFile(const fs::path &path, std::size_t bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << std::string(bytes, 'x');
}

StickSpace at(std::uint64_t capacity, std::uint64_t free, std::uint64_t worstCase)
{
    StickSpace s;
    s.capacityBytes = capacity;
    s.freeBytes = free;
    s.worstCaseBackupBytes = worstCase;
    return s;
}

}  // namespace

int main()
{
    // ---- the rule ------------------------------------------------------
    {
        // Nothing measured: say nothing. Every caller that has not been
        // taught to supply these yet must stay silent rather than warn.
        assert(!at(0, 0, 0).backupMayNotFit());

        // A 30 GB stick with room to spare.
        assert(!at(30 * Gb, 20 * Gb, 318 * Mb).backupMayNotFit());

        // The largest backup fits. That it takes the stick below what
        // Seabass likes to keep free is no reason to say that it may not.
        assert(!at(30 * Gb, 1200 * Mb, 812 * Mb).backupMayNotFit());

        // 800 MB free alone would not tell.
        assert(at(30 * Gb, 800 * Mb, 812 * Mb).backupMayNotFit());
        assert(!at(30 * Gb, 800 * Mb, 1 * Mb).backupMayNotFit());

        // Free to the byte is not enough: a save writes more than its backup.
        assert(at(30 * Gb, 100 * Mb, 100 * Mb).backupMayNotFit());
        std::cout << "case 1 (the largest backup against the free space) OK\n";
    }

    {
        // What a stick keeps in hand scales with it: 2% of a 256 GB stick is
        // 5.1 GB, and no stick keeps less than one.
        assert(at(256 * Gb, 0, 0).headroomBytes() == 256 * Gb / 50);
        assert(at(30 * Gb, 0, 0).headroomBytes() == Gb);
        std::cout << "case 2 (headroom scales with the device) OK\n";
    }

    // ---- the measurement ------------------------------------------------
    {
        const fs::path root = seabass::testing::scratchRoot() / "seabass-stick-space-test";
        fs::remove_all(root);

        // An absent stick measures as nothing rather than throwing.
        StickSpace missing = measureStickSpace(root / "not-there");
        assert(missing.capacityBytes == 0 && missing.worstCaseBackupBytes == 0);
        assert(!missing.backupMayNotFit());

        writeFile(root / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT", 3000);
        writeFile(root / "PIONEER" / "USBANLZ" / "P002" / "ANLZ0000.EXT", 5000);
        // .DAT counts too. This case used to assert it did not, on the
        // same stale claim the production comment carried: "no write
        // path here touches it". rekordbox_cue_writer.cpp has written
        // the .DAT's legacy PCOB list since 5282555e (2026-09-18), for
        // hot cues 1-3 and the memory cues, because cues written only
        // into PCO2 are invisible to XDJ-RX2-era players (issue #33).
        //
        // The test and the code agreed with each other and both were
        // wrong, which is why nothing caught it: the estimate was
        // missing roughly half the analysis bytes on a real stick, in
        // the direction that tells the user a backup fits.
        writeFile(root / "PIONEER" / "USBANLZ" / "P002" / "ANLZ0000.DAT", 7000);
        // Audio is not backed up by a cue save at all.
        writeFile(root / "Contents" / "track.mp3", 900000);
        writeFile(root / "PIONEER" / "rekordbox" / "export.pdb", 1000);

        StickSpace measured = measureStickSpace(root);
        assert(measured.capacityBytes > 0);
        assert(measured.worstCaseBackupBytes == 3000 + 5000 + 7000 + 1000);
        std::cout << "case 4 (analysis files of both kinds and catalogs counted, audio not) OK\n";

        // Seabass's rekordbox record and its companion (#368) go into every
        // catalog save's backup with the catalogs (save_loop.cpp), so they
        // count too; another file in Seabass/ does not.
        writeFile(root / "Seabass" / "rekordbox-baseline.tsv.gz", 200);
        writeFile(root / "Seabass" / "rekordbox-baseline-more.tsv.gz", 30);
        writeFile(root / "Seabass" / "beat-grids.tsv", 99999);
        assert(measureStickSpace(root).worstCaseBackupBytes == 3000 + 5000 + 7000 + 1000 + 200 + 30);
        std::cout << "case 4c (the rekordbox record and its companion counted with the catalogs) OK\n";

        // Free space alone: the same capacity and free figures, no walk, so
        // no backup size. What a save's tidy-up decides by.
        StickSpace freeOnly = measureStickFreeSpace(root);
        assert(freeOnly.capacityBytes == measured.capacityBytes);
        assert(freeOnly.worstCaseBackupBytes == 0);
        assert(freeOnly.freeBytes > 0);
        assert(freeOnly.headroomBytes() == measured.headroomBytes());
        StickSpace freeMissing = measureStickFreeSpace(root / "not-there");
        assert(freeMissing.capacityBytes == 0 && freeMissing.freeBytes == 0);
        std::cout << "case 4b (free space alone, no analysis walk) OK\n";

        fs::remove_all(root);
    }

    // NOT TESTED HERE, deliberately: that one unexaminable entry does
    // not end the walk.
    //
    // I wrote a case for it -- a symlink loop between two analysis files,
    // asserting both are still counted -- and it passed against the bug.
    // recursive_directory_iterator's order is unspecified, so when both
    // readable files happen to come before the loop they are counted
    // before the shared error_code ends the walk, and the assertion
    // holds for a reason that has nothing to do with the fix. Adding
    // more files only lowers the odds of a false pass; it does not
    // remove them, and a case that is right most of the time is the kind
    // this project has spent the day removing.
    //
    // The fix is still right: the iterator's error_code is the
    // iterator's, and the body's calls get their own. It is untested
    // because I could not find a way to test it that did not depend on
    // readdir order.

    // ---- what a write can use (#228) --------------------------------------
    {
        // On disk the memory figure does not count.
        assert(usableBytes({10 * Gb, false, 1 * Gb}) == 10 * Gb);
        // In memory the smaller one does, whichever it is.
        assert(usableBytes({10 * Gb, true, 1 * Gb}) == 1 * Gb);
        assert(usableBytes({1 * Gb, true, 10 * Gb}) == 1 * Gb);
        // Files in a tmpfs can move to swap, so free swap counts with it.
        assert(usableBytes({10 * Gb, true, 1 * Gb, 2 * Gb}) == 3 * Gb);
        assert(usableBytes({2 * Gb, true, 1 * Gb, 2 * Gb}) == 2 * Gb);
        assert(usableBytes({std::nullopt, true, 1 * Gb, 2 * Gb}) == 3 * Gb);
        assert(usableBytes({10 * Gb, false, 1 * Gb, 2 * Gb}) == 10 * Gb);
        // Memory that cannot be read refuses nothing by itself.
        assert(usableBytes({10 * Gb, true, std::nullopt}) == 10 * Gb);
        // A tmpfs without a size limit is as large as the memory, not full.
        assert(usableBytes({std::nullopt, true, 1 * Gb}) == 1 * Gb);
        assert(!usableBytes({std::nullopt, true, std::nullopt}));

        // A size of zero with nothing free is no answer; a full stick has one.
        assert(!filesystemBytesOf({0, 0, 0}));
        assert(filesystemBytesOf({16 * Gb, 0, 0}) == 0u);
        assert(filesystemBytesOf({16 * Gb, 2 * Gb, 1 * Gb}) == 1 * Gb);

        // What files grow by, for the cluster that asks for the most: the
        // largest one past the end of a cluster, the smallest inside one.
        ClusterGrowth past, inside, none;
        past.add(128 * 1024, 128 * 1024 + 1);
        assert(past.bytes() == 128 * 1024);
        inside.add(1, 64 * 1024);
        assert(inside.bytes() == 127 * 512);
        none.add(100, 200);
        none.add(5000, 1);
        assert(none.bytes() == 0);

        // The figures reach the one measurement everybody asks.
        spaceMeterForTesting() = [](const fs::path &, std::error_code &) { return SpaceFigures{10 * Gb, true, 3 * Mb}; };
        assert(availableBytes("anywhere") == 3 * Mb);
        spaceMeterForTesting() = {};

        // Not measured is not zero, and says why.
        std::error_code ec;
        assert(!availableBytes(seabass::testing::scratchRoot() / "not-there", ec) && ec);
        assert(availableBytes(seabass::testing::scratchRoot(), ec) && !ec);
#if defined(__linux__)
        // A real tmpfs is known for one. Every Linux system has one, if
        // only /dev.
        std::ifstream mounts("/proc/self/mounts");
        std::string device, folder, type, rest;
        bool checked = false;
        while (!checked && mounts >> device >> folder >> type && std::getline(mounts, rest)) {
            if (type == "tmpfs" || type == "devtmpfs") {
                const auto figures = measureSpaceFigures(folder, ec);
                checked = figures && figures->inMemory && figures->memoryBytes;
                // Only whether there is any: the amount changes by itself.
                assert(!checked || (figures->swapBytes > 0) == (seabass::infrastructure::system::freeSwapBytes() > 0));
            }
        }
        assert(checked);
        // /proc says 0 of 0 and is not in memory: no measurement, not a full one.
        assert(!measureSpaceFigures("/proc", ec));
        assert(ec);
#endif
        std::cout << "case 5 (a folder in memory has no more room than the memory) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
