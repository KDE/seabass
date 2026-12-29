// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include "application/ports/cancellation_token.hpp"

namespace seabass::application
{

struct VacuumPreflight
{
    std::string error;  // non-empty: archive unreadable
    // Non-empty: this backup is never vacuumed (see archive_refusal.hpp), and the
    // sentence says why. Nothing is counted as reclaimable then.
    std::string refused;
    std::uint64_t archiveBytes = 0;
    std::uint64_t sqliteFreeBytes = 0;  // freelist pages across the archive's databases
    std::uint64_t deadBytes = 0;        // zip dead space, reclaimed by the same rewrite
    std::uint64_t reclaimableBytes = 0; // sqliteFreeBytes + deadBytes
    bool suggested = false;             // reclaimableBytes > 0
    std::uint64_t estimatedBytes = 0;   // what the archive weighs after vacuuming
    std::uint64_t requiredFreeBytes = 0;  // for the temporary copy
    std::optional<std::uint64_t> availableFreeBytes;  // none: could not be measured
    bool enoughFreeSpace = false;
};

struct VacuumStickBackupOptions
{
    std::filesystem::path archivePath;
    CancellationToken cancel = CancellationToken::none();
    std::function<void(std::uint64_t bytesDone, std::uint64_t bytesTotal)> onProgress;
    std::uint64_t freeSpaceMarginBytes = 64u << 20;
};

struct VacuumOutcome
{
    enum class Status
    {
        Vacuumed,
        NothingToReclaim,
        Refused,  // never vacuumed: write-protected, or a link (message says which)
        NotEnoughSpace,
        Cancelled,
        Failed,
    };
    Status status = Status::Failed;
    std::string message;  // with Vacuumed: the drive did not confirm it, and what to do (#576)
    std::uint64_t bytesBefore = 0;
    std::uint64_t bytesAfter = 0;
    std::uint64_t reclaimedBytes = 0;
    std::size_t databasesVacuumed = 0;
    std::uint64_t requiredFreeBytes = 0;
    std::optional<std::uint64_t> availableFreeBytes;  // none: could not be measured
};

// Vacuuming a backup: unpack each SQLite database inside the archive,
// VACUUM it, and repack -- copy-to-temp + verify + atomic rename, exactly
// like compaction, so the old archive stays valid and browsable until the
// new one has verified. The rewrite also drops the archive's dead space,
// which is why reclaimableBytes counts both. Needs free space for the
// rewritten copy -- refused with exact numbers otherwise. Never touches
// the stick.
class VacuumStickBackup
{
public:
    static VacuumPreflight preflight(const std::filesystem::path &archivePath, std::uint64_t freeSpaceMarginBytes = 64u << 20);
    static VacuumOutcome execute(const VacuumStickBackupOptions &options);
    static std::filesystem::path temporaryPathFor(const std::filesystem::path &archivePath);
    // Where the database sets are unpacked while vacuuming: beside the
    // archive, never the system temp (RAM on most Linux desktops).
    static std::filesystem::path workingPathFor(const std::filesystem::path &archivePath);
};

}  // namespace seabass::application
