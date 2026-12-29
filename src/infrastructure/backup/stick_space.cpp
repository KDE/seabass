// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/backup/stick_space.hpp"

#include <algorithm>
#include <stdexcept>

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/available_memory.hpp"
#include "storageprobe/disk_space.hpp"

#if defined(__linux__)
#include <linux/magic.h>
#include <sys/vfs.h>
#endif

namespace seabass::infrastructure::backup
{

namespace fs = std::filesystem;

namespace
{

constexpr std::uint64_t OneGigabyte = 1024ull * 1024ull * 1024ull;

bool isAnalysisFile(const fs::path &path)
{
    // Compared as a path against ASCII literals; a non-ASCII extension is
    // simply neither, so only ASCII letters need folding.
    std::string ext = pathToGenericUtf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::toupper(c); });
    // Both, and the .DAT is not optional any more.
    //
    // This counted only .EXT on the stated grounds that "no write path
    // in Seabass touches it". That stopped being true on 2026-09-18
    // (5282555e): rekordbox_cue_writer.cpp writes the .DAT's legacy PCOB
    // list for hot cues 1-3 and the memory cues, because cues written
    // only into PCO2 are invisible to XDJ-RX2-era players (issue #33).
    //
    // So the worst case was missing roughly half the analysis bytes on a
    // stick, which is what backupMayNotFit() decides against and what
    // EditSessionHost's "Little room" dialog quotes at the user.
    // Understating there says a backup fits when it does not.
    return ext == ".EXT" || ext == ".DAT";
}

// The catalogs a save can rewrite whole. Small next to the analysis
// files, but a save that only touches settings backs up exactly these.
// With Seabass's rekordbox record and its companion (#368): every save
// that writes a catalog backs them up too (save_loop.cpp), so they are
// part of the same backup. paths::stickRekordboxBaseline and
// stickRekordboxBaselineMore, spelled out like the rest.
std::uint64_t catalogBytes(const fs::path &stickRoot)
{
    static const char *const catalogs[] = {
        "PIONEER/rekordbox/export.pdb",
        "PIONEER/rekordbox/exportExt.pdb",
        "PIONEER/rekordbox/exportLibrary.db",
        "Engine Library/Database2/m.db",
        "Seabass/rekordbox-baseline.tsv.gz",
        "Seabass/rekordbox-baseline-more.tsv.gz",
        "Seabass/engine-my-tags.tsv",
    };
    std::uint64_t total = 0;
    std::error_code ec;
    for (const char *relative : catalogs) {
        const fs::path candidate = stickRoot / relative;
        if (fs::is_regular_file(candidate, ec)) {
            const auto size = fs::file_size(candidate, ec);
            if (!ec) {
                total += size;
            }
        }
    }
    return total;
}

enum class Medium
{
    Disk,
    Memory,         // ramfs
    MemoryAndSwap,  // tmpfs
};

// Where the folder's filesystem keeps its files. macOS and Windows have
// their temporary folder on disk.
Medium mediumOf(const fs::path &folder)
{
#if defined(__linux__)
    struct statfs info = {};
    if (::statfs(folder.c_str(), &info) == 0) {
        switch (static_cast<std::uint32_t>(info.f_type)) {
        case TMPFS_MAGIC:
            return Medium::MemoryAndSwap;
        case RAMFS_MAGIC:
            return Medium::Memory;
        }
    }
#else
    (void)folder;
#endif
    return Medium::Disk;
}

}  // namespace

std::optional<std::uint64_t> filesystemBytesOf(const fs::space_info &info)
{
    if (info.capacity == 0 && info.available == 0) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(info.available);
}

std::optional<SpaceFigures> measureSpaceFigures(const fs::path &folder, std::error_code &ec)
{
    const fs::space_info info = storageprobe::diskSpace(folder, ec);
    if (ec) {
        return std::nullopt;
    }
    SpaceFigures figures;
    const Medium medium = mediumOf(folder);
    figures.inMemory = medium != Medium::Disk;
    figures.filesystemBytes = filesystemBytesOf(info);
    if (!figures.filesystemBytes && !figures.inMemory) {
        ec = std::make_error_code(std::errc::not_supported);
        return std::nullopt;
    }
    if (figures.inMemory) {
        figures.memoryBytes = system::availableMemoryBytes();
    }
    if (medium == Medium::MemoryAndSwap) {
        figures.swapBytes = system::freeSwapBytes();
    }
    return figures;
}

std::optional<std::uint64_t> usableBytes(const SpaceFigures &figures)
{
    if (!figures.inMemory || !figures.memoryBytes) {
        return figures.filesystemBytes;
    }
    const std::uint64_t memory = *figures.memoryBytes + figures.swapBytes;
    return std::min(figures.filesystemBytes.value_or(memory), memory);
}

SpaceMeter &spaceMeterForTesting()
{
    static SpaceMeter meter;
    return meter;
}

std::optional<std::uint64_t> availableBytes(const fs::path &path, std::error_code &ec)
{
    ec.clear();
    const SpaceMeter &meter = spaceMeterForTesting();
    const std::optional<SpaceFigures> figures = meter ? meter(path, ec) : measureSpaceFigures(path, ec);
    const std::optional<std::uint64_t> usable = figures ? usableBytes(*figures) : std::nullopt;
    if (!usable && !ec) {
        ec = std::make_error_code(std::errc::not_supported);
    }
    return usable;
}

std::optional<std::uint64_t> availableBytes(const fs::path &path)
{
    std::error_code ec;
    return availableBytes(path, ec);
}

void requireFreeSpace(const fs::path &folder, std::uint64_t needed, const std::string &toDo)
{
    const auto available = availableBytes(folder);
    if (available && *available < needed) {
        throw std::runtime_error("not enough free space in " + pathToUtf8(folder) + " " + toDo + ": needs "
                                 + std::to_string((needed + (1u << 20) - 1) >> 20) + " MB, "
                                 + std::to_string(*available >> 20) + " MB free");
    }
}

std::uint64_t StickSpace::headroomBytes() const
{
    return std::max<std::uint64_t>(OneGigabyte, capacityBytes / 50);  // 2%
}

bool StickSpace::backupMayNotFit() const
{
    // Nothing measured, so nothing to warn about.
    return capacityBytes != 0 && worstCaseBackupBytes >= freeBytes;
}

StickSpace measureStickFreeSpace(const fs::path &stickRoot)
{
    StickSpace measured;
    std::error_code ec;
    if (stickRoot.empty() || !fs::is_directory(stickRoot, ec)) {
        return measured;
    }

    const auto space = storageprobe::diskSpace(stickRoot, ec);
    if (ec) {
        return measured;  // an unreadable stick warns about nothing
    }
    measured.capacityBytes = space.capacity;
    // `available` rather than `free`: the latter counts space only root
    // may use, which nobody here can.
    measured.freeBytes = space.available;
    return measured;
}

StickSpace measureStickSpace(const fs::path &stickRoot)
{
    StickSpace measured = measureStickFreeSpace(stickRoot);
    if (measured.capacityBytes == 0) {
        return measured;
    }
    std::error_code ec;

    // Only the analysis tree is walked. It holds thousands of files on a
    // real stick and the whole point of measuring here is that it happens
    // while an edit page opens, so this stays a metadata-only walk of one
    // subtree rather than of the entire device.
    const fs::path analysisRoot = stickRoot / "PIONEER" / "USBANLZ";
    if (fs::is_directory(analysisRoot, ec)) {
        // The walk's error_code is the walk's alone. It used to be shared
        // with the calls in the body, so one entry whose is_regular_file
        // or file_size failed set it, the `!ec` in the loop condition
        // then ended the walk, and everything after that entry went
        // uncounted -- silently, and in the direction that says a backup
        // fits when it does not.
        for (fs::recursive_directory_iterator it(analysisRoot, fs::directory_options::skip_permission_denied, ec), end;
             it != end && !ec; it.increment(ec)) {
            std::error_code entryEc;
            if (!it->is_regular_file(entryEc) || entryEc || !isAnalysisFile(it->path())) {
                continue;
            }
            const auto size = it->file_size(entryEc);
            if (!entryEc) {
                measured.worstCaseBackupBytes += size;
            }
        }
    }
    measured.worstCaseBackupBytes += catalogBytes(stickRoot);
    return measured;
}

}  // namespace seabass::infrastructure::backup
