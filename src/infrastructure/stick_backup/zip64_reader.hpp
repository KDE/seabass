// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "infrastructure/stick_backup/archive_file.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"

namespace seabass::infrastructure::stick_backup
{

// Where the trailer structures sit. `centralDirectoryOffset` is also the
// end of the last entry's bytes, so `fileSize - centralDirectoryOffset`
// is the whole overhead term in the dead-space arithmetic.
struct ArchiveLayout
{
    std::uint64_t fileSize = 0;
    std::uint64_t centralDirectoryOffset = 0;
    std::uint64_t centralDirectorySize = 0;
    std::uint64_t zip64EndOfCentralDirectoryOffset = 0;
    std::uint64_t zip64LocatorOffset = 0;
    std::uint64_t endOfCentralDirectoryOffset = 0;
    std::uint64_t entryCount = 0;
};

// Reads archives written by Zip64Writer (and, structurally, any ZIP64
// archive with a single disk). Deliberately strict: every offset
// and count is checked against the file size before it is used, the
// EOCD must sit exactly at the end of the file (we never write a
// comment), and only STORE and deflated entries can be read back
// (readEntry inflates the deflated ones). A structurally broken file
// throws ArchiveFormatError from open(); it is the caller's job
// (archive_recovery) to decide what that means.
class Zip64Reader
{
public:
    static Zip64Reader open(const ArchiveFile &file);
    // Same, but a format problem yields nullopt (and the message, if
    // asked) instead of throwing. I/O errors still throw.
    static std::optional<Zip64Reader> tryOpen(const ArchiveFile &file, std::string *error = nullptr);

    const std::vector<CentralEntry> &entries() const { return m_entries; }
    const ArchiveLayout &layout() const { return m_layout; }
    // The comment of the end record: NamesAsStoredMark, or nothing.
    const std::string &endComment() const { return m_endComment; }
    std::optional<std::size_t> findEntry(std::string_view name) const;

    // Offset of the entry's first data byte; reads and validates the local
    // header on first use (signature, and the name must match the central
    // directory's -- tools like unzip trust the local name).
    std::uint64_t dataOffset(std::size_t index) const;

    // Runs dataOffset's checks for the given entries ahead of time, in
    // order of their local headers, reading the headers of nearby entries
    // in one read of at most `chunkBytes`, instead of two small reads per
    // entry. A header that passes fills the entry's slot. One that fails
    // is left alone: dataOffset reads it again on its own and throws the
    // same error, at the same entry, as without this call. Stops between
    // reads when `stop` returns true. Headers more than
    // HeaderReadMaxGapBytes apart are read separately. An I/O error on a
    // grouped read is swallowed: that read also covers the data between
    // the headers, which dataOffset never reads, so the group's entries
    // are simply left to dataOffset, which reads only their headers and
    // throws there if those bytes themselves cannot be read.
    static constexpr std::size_t HeaderReadChunkBytes = 4u << 20;
    static constexpr std::size_t HeaderReadMaxGapBytes = 16u << 10;
    void prefetchLocalHeaders(std::vector<std::size_t> indices, std::size_t chunkBytes = HeaderReadChunkBytes,
                              const std::function<bool()> &stop = {}) const;

    // For entries written with a data descriptor: the descriptor after the
    // data must carry the central directory's CRC and sizes. Our own
    // restore never reads it, but third-party tools do, and a zeroed one
    // is exactly the kind of "structurally fine, subtly wrong" tail the
    // crash-recovery rule must reject. True for entries without one.
    bool verifyDataDescriptor(std::size_t index) const;

    // Bytes the entry occupies in the file: local header + data + data
    // descriptor. Sums to `centralDirectoryOffset` minus dead space.
    std::uint64_t footprint(std::size_t index) const;

    void readEntry(std::size_t index, const std::function<void(std::span<const std::byte>)> &sink,
                   std::size_t chunkSize = 1u << 20) const;
    // The entry's whole content as a string. The CRC of what was read is
    // compared with the central directory's, and a mismatch throws
    // ArchiveFormatError: an entry whose bytes changed on the medium is
    // not returned as if it were fine.
    std::string readEntryToString(std::size_t index) const;

    // The entry's whole content as a string, WITHOUT the CRC comparison
    // (sizes and inflate errors are still checked, as in readEntry). Only
    // for readers that must stay exactly as usable with one damaged byte
    // as they were before the CRC check existed: restore, browsing a
    // backup, the backup history, archive recovery, and the analysis-file
    // source, whose bytes go to a parser that reports damage itself (and a
    // restore stays safe because writeEntry checks every byte it writes).
    // Every other reader uses readEntryToString.
    std::string readEntryToStringUnchecked(std::size_t index) const;

    // Fills `out` from the entry's data bytes at `offset` (up to out.size()):
    // enough to read a file header -- a database's, to measure its free
    // pages -- without streaming the whole entry. Returns the number of
    // bytes read, and 0 for an entry that is not stored (its raw bytes are
    // compressed, not the file's header) or that holds no data: callers
    // treat a short read as "no header", so a reused buffer can never
    // hold an earlier entry's bytes.
    std::size_t readEntryData(std::size_t index, std::span<std::byte> out, std::uint64_t offset = 0) const;

    // Streams the entry and compares its CRC32 with the central directory.
    bool verifyCrc(std::size_t index) const;

private:
    Zip64Reader(const ArchiveFile &file, ArchiveLayout layout, std::vector<CentralEntry> entries);
    // dataOffset's checks on a local header already read; `readName`
    // gives the local name's bytes, asked for only once the header passed.
    std::uint64_t checkedDataOffset(const CentralEntry &entry, std::span<const std::byte> header,
                                    const std::function<std::vector<std::byte>(std::uint16_t)> &readName) const;

    const ArchiveFile *m_file;
    ArchiveLayout m_layout;
    std::vector<CentralEntry> m_entries;
    std::string m_endComment;
    std::unordered_map<std::string, std::size_t> m_indexByName;
    mutable std::vector<std::optional<std::uint64_t>> m_dataOffsets;
};

}  // namespace seabass::infrastructure::stick_backup
