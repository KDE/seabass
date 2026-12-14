// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <iostream>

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

    std::cout << "all cases passed\n";
    return 0;
}
