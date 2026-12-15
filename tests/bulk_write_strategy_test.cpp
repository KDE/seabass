// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <iostream>
#include <string>

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/bulk_write_strategy.hpp"

using namespace seabass::infrastructure;

int main()
{
    // A handful of edits never triggers the whole-file route, even
    // against a tiny file where the math would otherwise favor it.
    {
        BulkWriteStrategyInputs inputs;
        inputs.itemCount = 3;
        inputs.existingFileBytes = 1024;
        inputs.knownSequentialBytesPerSec = 50.0 * 1024 * 1024;
        assert(!shouldUseWholeFileReplace(inputs));
        std::cout << "case 1 (few items -> direct path regardless of size) OK\n";
    }

    // Many items, a small/fast-to-copy existing file, known-fast stick ->
    // whole-file route clearly wins.
    {
        BulkWriteStrategyInputs inputs;
        inputs.itemCount = 500;
        inputs.existingFileBytes = 2 * 1024 * 1024;
        inputs.knownSequentialBytesPerSec = 50.0 * 1024 * 1024;
        assert(shouldUseWholeFileReplace(inputs));
        std::cout << "case 2 (many items, small file, fast stick -> whole-file) OK\n";
    }

    // Many items, but the existing file is huge -> copying it (twice)
    // would take longer than just doing the direct writes.
    {
        BulkWriteStrategyInputs inputs;
        inputs.itemCount = 500;
        inputs.existingFileBytes = static_cast<std::uintmax_t>(20) * 1024 * 1024 * 1024;
        inputs.knownSequentialBytesPerSec = 5.0 * 1024 * 1024;
        assert(!shouldUseWholeFileReplace(inputs));
        std::cout << "case 3 (huge existing file -> direct path) OK\n";
    }

    // The minimum-item floor holds even when the size/throughput math
    // alone would say yes.
    {
        BulkWriteStrategyInputs inputs;
        inputs.itemCount = 5;
        inputs.existingFileBytes = 1024;
        inputs.knownSequentialBytesPerSec = 1.0;  // deliberately terrible
        assert(!shouldUseWholeFileReplace(inputs));
        std::cout << "case 4 (min-item floor holds regardless of math) OK\n";
    }

    // No known throughput -> falls back to the conservative default
    // rather than refusing outright; still finds the clear win here.
    {
        BulkWriteStrategyInputs inputs;
        inputs.itemCount = 1000;
        inputs.existingFileBytes = 1024;
        assert(shouldUseWholeFileReplace(inputs));
        std::cout << "case 5 (unknown throughput -> conservative fallback still decides) OK\n";
    }

    // anyItemCount (a save of playlist edits alone) drops the floor but not
    // the estimate: one item on a small file takes the copy, one item on a
    // file too large to copy twice in its time does not, and zero items
    // never does.
    {
        BulkWriteStrategyInputs inputs;
        inputs.anyItemCount = true;
        inputs.itemCount = 1;
        inputs.existingFileBytes = 150 * 1024;
        assert(shouldUseWholeFileReplace(inputs));
        inputs.existingFileBytes = 20ull * 1024 * 1024;
        assert(!shouldUseWholeFileReplace(inputs));
        inputs.existingFileBytes = 150 * 1024;
        inputs.itemCount = 0;
        assert(!shouldUseWholeFileReplace(inputs));
        inputs.itemCount = 1;
        inputs.anyItemCount = false;
        assert(!shouldUseWholeFileReplace(inputs));
        std::cout << "case 5b (any item count: the estimate alone decides, never for zero) OK\n";
    }

    // Room for two copies on both sides, the scratch side counted by the
    // memory when it is in memory (#228). Not measured is no room.
    {
        constexpr std::uint64_t Mb = 1024 * 1024;
        std::optional<backup::SpaceFigures> target;
        std::optional<backup::SpaceFigures> scratch;
        backup::spaceMeterForTesting() = [&](const std::filesystem::path &folder, std::error_code &ec) {
            const auto &figures = folder == "target" ? target : scratch;
            if (!figures) {
                ec = std::make_error_code(std::errc::io_error);
            }
            return figures;
        };
        const auto room = [] { return hasRoomForWholeFileReplace("target", "scratch", 10 * Mb); };
        target = backup::SpaceFigures{20 * Mb, false, std::nullopt};
        scratch = backup::SpaceFigures{16000 * Mb, true, 20 * Mb};
        assert(room());
        scratch->memoryBytes = 20 * Mb - 1;
        assert(!room() && "the tmpfs limit is not the memory there is");
        scratch->memoryBytes.reset();
        assert(room() && "no memory figure, no refusal");
        target->filesystemBytes = 20 * Mb - 1;
        assert(!room());
        target.reset();
        assert(!room());
        target = backup::SpaceFigures{20 * Mb, false, std::nullopt};
        scratch.reset();
        assert(!room());
        backup::spaceMeterForTesting() = {};
        std::cout << "case 6 (room for two copies on both sides, memory counted) OK\n";
    }

    // Closing a file costs a tenth of a second on a FAT stick mounted with
    // "flush", and a direct write pays it for every file it closes. Where
    // closes are free the floor is where it always was, 15 items of 0.2 s;
    // where they cost, it is reached in fewer items, and the copy of a
    // larger database pays for itself sooner. The size comparison still
    // holds: a database too large to copy twice stays direct.
    {
        constexpr std::uintmax_t Mb = 1024 * 1024;
        BulkWriteStrategyInputs inputs;
        inputs.existingFileBytes = 3 * Mb + Mb / 2;  // the bench stick's m.db
        inputs.itemCount = 14;
        assert(!shouldUseWholeFileReplace(inputs) && "free closes: 14 items stay under the floor");
        inputs.itemCount = 15;
        assert(shouldUseWholeFileReplace(inputs) && "free closes: 15 items reach it, as before");

        inputs.closeSeconds = 0.1;
        inputs.closesPerItem = 9;
        inputs.itemCount = 2;
        assert(!shouldUseWholeFileReplace(inputs) && "2 x 1.1 s is under the 3 s floor");
        inputs.itemCount = 3;
        assert(shouldUseWholeFileReplace(inputs) && "3 x 1.1 s reaches it and beats the copy");
        inputs.closeSeconds = 0.0;
        assert(!shouldUseWholeFileReplace(inputs) && "the same 3 items with free closes do not");

        inputs.existingFileBytes = 50 * Mb;  // a real library's m.db: 30 s to copy twice, with the margin
        inputs.closeSeconds = 0.1;
        inputs.itemCount = 20;
        assert(!shouldUseWholeFileReplace(inputs) && "22 s of direct writing does not beat 30 s of copying");
        inputs.itemCount = 30;
        assert(shouldUseWholeFileReplace(inputs) && "33 s does");
        inputs.closeSeconds = 0.0;
        assert(!shouldUseWholeFileReplace(inputs) && "without the close cost it took 151 items");

        inputs.closesPerItem = -1;
        inputs.closeSeconds = 0.1;
        inputs.existingFileBytes = 3 * Mb + Mb / 2;
        inputs.itemCount = 14;
        assert(!shouldUseWholeFileReplace(inputs) && "a nonsense count costs nothing extra");
        std::cout << "case 7 (the close cost of a FAT stick with flush counts per item) OK\n";
    }

    // Which mounts cost a close: the vfat one with "flush" in its own
    // options, by the longest mount point the path is under, the last
    // mount on a point winning, with mountinfo's escapes read.
    {
        const std::string info =
            "29 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw\n"
            "98 34 7:13 / /mnt/BENCHFAT rw,nosuid,nodev,noexec,relatime shared:68 - vfat /dev/loop13 "
            "rw,uid=1000,gid=1000,fmask=0022,dmask=0022,codepage=437,iocharset=iso8859-1,shortname=mixed,utf8,flush,"
            "errors=remount-ro\n"
            "4808 34 7:53 / /mnt/BENCHEXFAT rw,nosuid,nodev,noexec,relatime shared:1421 - exfat /dev/loop53 "
            "rw,uid=1000,gid=1000,fmask=0022,dmask=0022,iocharset=utf8,errors=remount-ro\n"
            "120 34 8:17 / /media/sebas/MY\\040STICK rw,relatime shared:80 - vfat /dev/sdb1 rw,flush,utf8\n"
            "121 34 8:33 / /media/sebas/NOFLUSH rw,relatime shared:81 - vfat /dev/sdc1 rw,utf8\n"
            "122 98 8:49 / /mnt/BENCHFAT/inner rw,relatime shared:82 - ext4 /dev/sdd1 rw\n"
            "130 34 8:65 / /media/sebas/TWICE rw,relatime shared:83 - vfat /dev/sde1 rw,flush\n"
            "131 34 8:81 / /media/sebas/TWICE rw,relatime shared:84 - ext4 /dev/sdf1 rw\n";
        assert(closeSecondsFromMountInfo(info, "/mnt/BENCHFAT/stick/Engine Library/Database2") == 0.1);
        assert(closeSecondsFromMountInfo(info, "/mnt/BENCHFAT") == 0.1);
        assert(closeSecondsFromMountInfo(info, "/mnt/BENCHEXFAT/stick") == 0.0 && "exFAT does not sleep");
        assert(closeSecondsFromMountInfo(info, "/mnt/BENCHFATTER/x") == 0.0 && "a name prefix is not a mount");
        assert(closeSecondsFromMountInfo(info, "/media/sebas/MY STICK/PIONEER") == 0.1 && "escaped space");
        assert(closeSecondsFromMountInfo(info, "/media/sebas/NOFLUSH/PIONEER") == 0.0 && "vfat without flush");
        assert(closeSecondsFromMountInfo(info, "/mnt/BENCHFAT/inner/m.db") == 0.0 && "the deeper mount decides");
        assert(closeSecondsFromMountInfo(info, "/media/sebas/TWICE/x") == 0.0 && "the last mount on a point");
        assert(closeSecondsFromMountInfo(info, "/home/sebas") == 0.0);
        assert(closeSecondsFromMountInfo("", "/mnt/BENCHFAT") == 0.0);
        assert(closeSecondsFromMountInfo("garbage line\n- vfat x flush\n", "/mnt/BENCHFAT") == 0.0);
        std::cout << "case 8 (vfat with flush is told from mountinfo) OK\n";
    }

    // What saves measured of the stick decides, with the figures the WS2
    // library on a USB 2 stick gave on 2026-12-14: m.db 3.58 MB, written
    // at 9.2 MB/s, an Engine playlist edit 0.33 s; exportLibrary.db about
    // 1.7 MB, a OneLibrary edit 0.29 s and its fold 0.43 s.
    {
        constexpr double MB = 1024.0 * 1024.0;
        const auto mb = [](double v) { return static_cast<std::uintmax_t>(v * 1024 * 1024); };
        BulkWriteStrategyInputs engine;
        engine.anyItemCount = true;
        engine.existingFileBytes = mb(3.58);
        engine.itemCount = 10;
        // Unmeasured: 10 x 0.2 s against a copy at 5 MB/s, direct.
        assert(!shouldUseWholeFileReplace(engine));
        engine.measuredWriteBytesPerSec = 9.2 * MB;
        engine.measuredEditSeconds = 0.33;
        // 10 x 0.33 = 3.3 s against (0.05 + 2 x 0.39) x 1.5 = 1.24 s: the copy.
        assert(shouldUseWholeFileReplace(engine));
        // One edit, 0.33 s, is still cheaper written straight in.
        engine.itemCount = 1;
        assert(!shouldUseWholeFileReplace(engine));

        BulkWriteStrategyInputs oneLibrary;
        oneLibrary.anyItemCount = true;
        oneLibrary.existingFileBytes = mb(1.7);
        oneLibrary.itemCount = 1;
        assert(!shouldUseWholeFileReplace(oneLibrary));
        oneLibrary.measuredWriteBytesPerSec = 9.2 * MB;
        oneLibrary.measuredEditSeconds = 0.29;
        // Without the fold, 0.29 s against 0.63 s: direct.
        assert(!shouldUseWholeFileReplace(oneLibrary));
        oneLibrary.measuredFoldSeconds = 0.43;
        // 0.29 + 0.43 = 0.72 s against 0.63 s: the copy.
        assert(shouldUseWholeFileReplace(oneLibrary));

        // A measured write speed comes before the Performance page's read
        // speed: a stick that reads fast and writes slowly keeps writing
        // directly.
        BulkWriteStrategyInputs slowWriter = engine;
        slowWriter.itemCount = 10;
        slowWriter.knownSequentialBytesPerSec = 50.0 * MB;
        slowWriter.measuredWriteBytesPerSec.reset();
        assert(shouldUseWholeFileReplace(slowWriter));
        slowWriter.measuredWriteBytesPerSec = 1.0 * MB;
        assert(!shouldUseWholeFileReplace(slowWriter));

        // A playlist edit's measured time is not a sync item's: outside a
        // save of playlist edits alone, items cost the conservative 0.2 s.
        BulkWriteStrategyInputs sync;
        sync.itemCount = 20;
        sync.existingFileBytes = mb(10);
        sync.measuredWriteBytesPerSec = 10.0 * MB;
        sync.measuredEditSeconds = 0.01;
        // 20 x 0.2 = 4 s against (0.05 + 2) x 1.5 = 3.08 s.
        assert(shouldUseWholeFileReplace(sync));
        std::cout << "case 9 (measured write speed, edit cost and fold decide) OK\n";
    }

    // Until a save has measured how the stick writes, the Performance
    // page's read speed is no write speed: a USB 3 stick that reads at
    // 120 MB/s, ten edits at 0.3 s on a 100 MB exportLibrary.db. At its
    // read speed the copy would look like 2.5 s against 3 s; written at
    // the 5 MB/s fallback it is over 20 s, so the edits go straight in.
    // A measured write speed decides as soon as there is one.
    {
        constexpr double MB = 1024.0 * 1024.0;
        BulkWriteStrategyInputs usb3;
        usb3.anyItemCount = true;
        usb3.itemCount = 10;
        usb3.existingFileBytes = 100ull * 1024 * 1024;
        usb3.knownSequentialBytesPerSec = 120.0 * MB;
        usb3.measuredEditSeconds = 0.3;
        assert(!shouldUseWholeFileReplace(usb3) && "the read speed is not taken as the write speed");
        usb3.measuredWriteBytesPerSec = 200.0 * MB;
        assert(shouldUseWholeFileReplace(usb3) && "a measured write speed decides");
        std::cout << "case 8 (no write speed measured: the fallback, not the read speed) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
