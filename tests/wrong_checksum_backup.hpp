// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"

namespace seabass::testing
{

// Makes the full stick backup at `archive` one that Verify Backup finds
// damaged and asks about: a whole archive whose CRCs all match, with a file
// whose SHA-256 is not the one its manifest has. A byte flipped in the
// file itself would not do: Verify then stops at the CRC, as an error, and
// asks nothing. False when there is no such backup or it holds no file.
inline bool breakOneChecksum(const std::filesystem::path &archive)
{
    namespace backup = infrastructure::stick_backup;
    if (!std::filesystem::exists(archive)) {
        return false;
    }
    backup::PosixArchiveFile file(archive, backup::PosixArchiveFile::OpenMode::ReadWriteExisting);
    std::vector<backup::CentralEntry> carried;
    std::string endComment;
    std::optional<backup::BackupManifest> manifest;
    {
        const auto reader = backup::Zip64Reader::open(file);
        const auto index = reader.findEntry(backup::ManifestEntryName);
        if (!index) {
            return false;
        }
        manifest = backup::BackupManifest::parse(reader.readEntryToString(*index));
        carried = reader.entries();
        carried.erase(carried.begin() + static_cast<std::ptrdiff_t>(*index));
        endComment = reader.endComment();
    }
    if (!manifest) {
        return false;
    }
    const auto row = std::find_if(manifest->rows.begin(), manifest->rows.end(), [](const backup::ManifestRow &r) {
        return r.kind == backup::ManifestRow::Kind::File;
    });
    if (row == manifest->rows.end()) {
        return false;
    }
    row->sha256[0] ^= 0x01;
    // As an update writes it: the new manifest and index after what is there.
    backup::Zip64Writer writer(file, std::move(carried));
    writer.finish(manifest->serialize(), std::string(backup::ManifestEntryName), manifest->createdAtUnix, endComment);
    return true;
}

// The ordinary damage: one byte of `entryName`'s data in the backup is
// another one, so its CRC is wrong. Of a folder ("Contents/"), which has no
// data, it is one of the time in its header. The same call again mends it.
// False when there is no such entry.
inline bool flipAByteOf(const std::filesystem::path &archive, const std::string &entryName)
{
    namespace backup = infrastructure::stick_backup;
    std::uint64_t at = 0;
    {
        backup::PosixArchiveFile file(archive, backup::PosixArchiveFile::OpenMode::ReadOnly);
        const auto reader = backup::Zip64Reader::open(file);
        const auto index = reader.findEntry(entryName);
        if (!index) {
            return false;
        }
        const backup::CentralEntry &entry = reader.entries()[*index];
        if (!entry.isDirectory && entry.compressedSize == 0) {
            return false;
        }
        constexpr std::uint64_t TimeInHeader = 10;
        at = entry.isDirectory ? entry.localHeaderOffset + TimeInHeader
                               : reader.dataOffset(*index) + entry.compressedSize / 2;
    }
    std::fstream bytes(archive, std::ios::binary | std::ios::in | std::ios::out);
    bytes.seekg(static_cast<std::streamoff>(at));
    const int byte = bytes.get();
    bytes.seekp(static_cast<std::streamoff>(at));
    bytes.put(static_cast<char>(byte ^ 0x01));
    bytes.flush();
    return static_cast<bool>(bytes);
}

}  // namespace seabass::testing
