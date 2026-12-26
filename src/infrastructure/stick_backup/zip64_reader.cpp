// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/zip64_reader.hpp"

#include <zlib.h>

#include <algorithm>
#include <utility>

#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::stick_backup
{

using namespace zip;

namespace
{

std::vector<std::byte> readRange(const ArchiveFile &file, std::uint64_t offset, std::size_t length)
{
    std::vector<std::byte> out(length);
    file.readAt(offset, out);
    return out;
}

struct ParsedExtras
{
    std::optional<std::uint64_t> uncompressedSize;
    std::optional<std::uint64_t> compressedSize;
    std::optional<std::uint64_t> localHeaderOffset;
    std::optional<std::int64_t> mtimeUnix;
};

// Walks the extra-field blocks of one central-directory entry, insisting
// on exactly the shape Zip64Writer produces: an optional ZIP64 block
// (present iff a 32-bit field saturated, carrying exactly the saturated
// fields in order) followed by the extended-timestamp block with just the
// mtime. Anything else is damage.
ParsedExtras parseExtras(std::span<const std::byte> extra, bool expectSize, bool expectOffset, const std::string &name)
{
    ParsedExtras result;
    std::size_t pos = 0;
    bool sawZip64 = false;
    bool sawTimestamp = false;
    while (pos < extra.size()) {
        std::uint16_t id = readU16(extra, pos, "extra field header");
        std::uint16_t length = readU16(extra, pos + 2, "extra field header");
        pos += 4;
        requireRange(extra, pos, length, "extra field body");
        std::span<const std::byte> body = extra.subspan(pos, length);
        if (id == Zip64ExtraId) {
            if (sawZip64 || sawTimestamp || (!expectSize && !expectOffset)) {
                throw ArchiveFormatError("unexpected zip64 extra field in " + name);
            }
            sawZip64 = true;
            std::size_t at = 0;
            if (expectSize) {
                result.uncompressedSize = readU64(body, at, "zip64 uncompressed size");
                result.compressedSize = readU64(body, at + 8, "zip64 compressed size");
                at += 16;
            }
            if (expectOffset) {
                result.localHeaderOffset = readU64(body, at, "zip64 local header offset");
                at += 8;
            }
            if (at != length) {
                throw ArchiveFormatError("zip64 extra field has the wrong length in " + name);
            }
        } else if (id == ExtendedTimestampExtraId) {
            if (sawTimestamp || length != 5 || std::to_integer<unsigned>(body[0]) != 0x01) {
                throw ArchiveFormatError("malformed extended timestamp in " + name);
            }
            sawTimestamp = true;
            result.mtimeUnix = static_cast<std::int32_t>(readU32(body, 1, "extended timestamp"));
        } else {
            throw ArchiveFormatError("unknown extra field in " + name);
        }
        pos += length;
    }
    if ((expectSize || expectOffset) && !sawZip64) {
        throw ArchiveFormatError("zip64 marker without a zip64 extra field in " + name);
    }
    if (!sawTimestamp) {
        throw ArchiveFormatError("missing extended timestamp in " + name);
    }
    return result;
}

}  // namespace

Zip64Reader::Zip64Reader(const ArchiveFile &file, ArchiveLayout layout, std::vector<CentralEntry> entries)
    : m_file(&file), m_layout(std::move(layout)), m_entries(std::move(entries)), m_dataOffsets(m_entries.size())
{
    m_indexByName.reserve(m_entries.size());
    for (std::size_t i = 0; i < m_entries.size(); ++i) {
        m_indexByName.emplace(m_entries[i].name, i);
    }
}

std::optional<Zip64Reader> Zip64Reader::tryOpen(const ArchiveFile &file, std::string *error)
{
    try {
        return open(file);
    } catch (const ArchiveFormatError &e) {
        if (error != nullptr) {
            *error = e.what();
        }
        return std::nullopt;
    }
}

Zip64Reader Zip64Reader::open(const ArchiveFile &file)
{
    const std::uint64_t fileSize = file.size();
    if (fileSize < EndOfCentralDirectorySize) {
        throw ArchiveFormatError("file too small to be an archive");
    }

    // The EOCD is the last thing in the file but for its comment, which is
    // only ever NamesAsStoredMark. Tolerate a comment (scan backward) only
    // as far as the format allows, and insist the comment length agrees
    // with the distance to EOF -- that is what rejects a stray signature
    // inside entry data.
    const std::size_t tailLength =
        static_cast<std::size_t>(std::min<std::uint64_t>(fileSize, EndOfCentralDirectorySize + MaxCommentLength));
    const std::uint64_t tailStart = fileSize - tailLength;
    std::vector<std::byte> tail = readRange(file, tailStart, tailLength);

    std::optional<std::size_t> eocdInTail;
    for (std::size_t i = tailLength - EndOfCentralDirectorySize + 1; i-- > 0;) {
        if (readU32(tail, i) == EndOfCentralDirectorySignature
            && readU16(tail, i + 20) == tailLength - (i + EndOfCentralDirectorySize)) {
            eocdInTail = i;
            break;
        }
    }
    if (!eocdInTail) {
        throw ArchiveFormatError("no end-of-central-directory record");
    }
    ArchiveLayout layout;
    layout.fileSize = fileSize;
    layout.endOfCentralDirectoryOffset = tailStart + *eocdInTail;

    std::uint64_t entryCount = 0;
    std::uint64_t centralDirectorySize = 0;
    std::uint64_t centralDirectoryOffset = 0;
    if (readU16(tail, *eocdInTail + 4) != 0 || readU16(tail, *eocdInTail + 6) != 0) {
        throw ArchiveFormatError("multi-disk archives are not supported");
    }

    // Zip64Writer always emits the zip64 record and locator, so their
    // absence is damage, not a legacy layout -- no fallback to the 16/32-
    // bit EOCD fields. (A zeroed locator would otherwise read as a valid,
    // slightly different archive, which the crash-recovery rule must
    // never accept.)
    if (layout.endOfCentralDirectoryOffset < Zip64LocatorSize + Zip64EndOfCentralDirectorySize) {
        throw ArchiveFormatError("no room for a zip64 end-of-central-directory record");
    }
    std::vector<std::byte> locator = readRange(file, layout.endOfCentralDirectoryOffset - Zip64LocatorSize, Zip64LocatorSize);
    if (readU32(locator, 0) != Zip64LocatorSignature) {
        throw ArchiveFormatError("missing zip64 end-of-central-directory locator");
    }
    layout.zip64LocatorOffset = layout.endOfCentralDirectoryOffset - Zip64LocatorSize;
    if (readU32(locator, 4) != 0 || readU32(locator, 16) != 1) {
        throw ArchiveFormatError("multi-disk zip64 archives are not supported");
    }
    std::uint64_t zip64EocdOffset = readU64(locator, 8);
    if (zip64EocdOffset + Zip64EndOfCentralDirectorySize > layout.zip64LocatorOffset) {
        throw ArchiveFormatError("zip64 end-of-central-directory offset out of range");
    }
    std::vector<std::byte> zip64Eocd = readRange(file, zip64EocdOffset, Zip64EndOfCentralDirectorySize);
    if (readU32(zip64Eocd, 0) != Zip64EndOfCentralDirectorySignature) {
        throw ArchiveFormatError("bad zip64 end-of-central-directory signature");
    }
    if (readU32(zip64Eocd, 16) != 0 || readU32(zip64Eocd, 20) != 0) {
        throw ArchiveFormatError("multi-disk zip64 archives are not supported");
    }
    if (readU64(zip64Eocd, 4) != Zip64EndOfCentralDirectorySize - 12 || readU16(zip64Eocd, 12) != VersionMadeBy
        || readU16(zip64Eocd, 14) != VersionNeeded || readU64(zip64Eocd, 24) != readU64(zip64Eocd, 32)) {
        throw ArchiveFormatError("zip64 end-of-central-directory record is malformed");
    }
    layout.zip64EndOfCentralDirectoryOffset = zip64EocdOffset;
    entryCount = readU64(zip64Eocd, 32);
    centralDirectorySize = readU64(zip64Eocd, 40);
    centralDirectoryOffset = readU64(zip64Eocd, 48);
    // The 16/32-bit EOCD copies must agree with the zip64 record (or be
    // saturated markers) -- disagreement means one of them was damaged.
    std::uint64_t eocdCountOnDisk = readU16(tail, *eocdInTail + 8);
    std::uint64_t eocdCount = readU16(tail, *eocdInTail + 10);
    std::uint64_t eocdSize = readU32(tail, *eocdInTail + 12);
    std::uint64_t eocdOffset = readU32(tail, *eocdInTail + 16);
    if (eocdCountOnDisk != eocdCount || (eocdCount != Max16 && eocdCount != entryCount)
        || (eocdSize != Max32 && eocdSize != centralDirectorySize) || (eocdOffset != Max32 && eocdOffset != centralDirectoryOffset)) {
        throw ArchiveFormatError("end-of-central-directory record disagrees with the zip64 record");
    }

    const std::uint64_t centralDirectoryEnd = layout.zip64EndOfCentralDirectoryOffset;
    if (centralDirectoryOffset > centralDirectoryEnd || centralDirectorySize > centralDirectoryEnd - centralDirectoryOffset) {
        throw ArchiveFormatError("central directory out of range");
    }
    // Divided, not multiplied. entryCount is a u64 read straight out of
    // the file, so `entryCount * CentralDirectoryEntrySize` overflows
    // for a large enough value and the comparison then passes -- after
    // which entries.reserve(entryCount) below throws std::length_error
    // or std::bad_alloc. tryOpen() catches ArchiveFormatError and
    // nothing else, so that escapes, and this class's contract is that
    // a corrupt archive reads back as nullopt rather than throwing at
    // its caller.
    //
    // The division says the same thing without the overflow: no more
    // entries than the directory has room for.
    if (entryCount > centralDirectorySize / CentralDirectoryEntrySize) {
        throw ArchiveFormatError("central directory too small for its entry count");
    }
    layout.centralDirectoryOffset = centralDirectoryOffset;
    layout.centralDirectorySize = centralDirectorySize;
    layout.entryCount = entryCount;

    std::vector<std::byte> directory = readRange(file, centralDirectoryOffset, static_cast<std::size_t>(centralDirectorySize));
    std::vector<CentralEntry> entries;
    entries.reserve(static_cast<std::size_t>(entryCount));
    std::size_t pos = 0;
    for (std::uint64_t n = 0; n < entryCount; ++n) {
        if (readU32(directory, pos, "central directory entry") != CentralDirectorySignature) {
            throw ArchiveFormatError("bad central directory entry signature");
        }
        std::uint16_t versionMadeBy = readU16(directory, pos + 4);
        std::uint16_t versionNeeded = readU16(directory, pos + 6);
        std::uint16_t flags = readU16(directory, pos + 8);
        std::uint16_t method = readU16(directory, pos + 10);
        DosDateTime stamp{readU16(directory, pos + 14), readU16(directory, pos + 12)};
        std::uint32_t crc = readU32(directory, pos + 16);
        std::uint32_t compressed32 = readU32(directory, pos + 20);
        std::uint32_t uncompressed32 = readU32(directory, pos + 24);
        std::uint16_t nameLength = readU16(directory, pos + 28);
        std::uint16_t extraLength = readU16(directory, pos + 30);
        std::uint16_t commentLength = readU16(directory, pos + 32);
        std::uint16_t diskNumberStart = readU16(directory, pos + 34);
        std::uint16_t internalAttributes = readU16(directory, pos + 36);
        std::uint32_t externalAttributes = readU32(directory, pos + 38);
        std::uint32_t offset32 = readU32(directory, pos + 42);
        pos += CentralDirectoryEntrySize;

        requireRange(directory, pos, static_cast<std::size_t>(nameLength) + extraLength + commentLength, "central directory entry");
        std::string name(reinterpret_cast<const char *>(directory.data() + pos), nameLength);
        std::span<const std::byte> extra(directory.data() + pos + nameLength, extraLength);
        pos += static_cast<std::size_t>(nameLength) + extraLength + commentLength;

        if (name.empty()) {
            throw ArchiveFormatError("central directory entry with an empty name");
        }
        // Every field Zip64Writer sets to a constant must read back as
        // that constant -- there is no legitimate reason for any of these
        // to differ, so a difference is damage.
        if (versionMadeBy != VersionMadeBy || versionNeeded != VersionNeeded
            || (method != MethodStore && method != MethodDeflate) || commentLength != 0
            || diskNumberStart != 0 || internalAttributes != 0 || (flags & ~(FlagUtf8Names | FlagDataDescriptor)) != 0
            || (flags & FlagUtf8Names) == 0) {
            throw ArchiveFormatError("central directory entry has unexpected header fields: " + name);
        }
        const bool expectSize = uncompressed32 == Max32 || compressed32 == Max32;
        ParsedExtras extras = parseExtras(extra, expectSize, offset32 == Max32, name);

        CentralEntry entry;
        entry.name = std::move(name);
        entry.method = method;
        entry.size = expectSize ? extras.uncompressedSize.value_or(Max32) : uncompressed32;
        entry.compressedSize = expectSize ? extras.compressedSize.value_or(Max32) : compressed32;
        if (entry.method == MethodStore && entry.compressedSize != entry.size) {
            throw ArchiveFormatError("stored entry with mismatched sizes: " + entry.name);
        }
        entry.localHeaderOffset = offset32 == Max32 ? extras.localHeaderOffset.value_or(Max32) : offset32;
        if (entry.localHeaderOffset + LocalFileHeaderSize > centralDirectoryOffset) {
            throw ArchiveFormatError("entry offset past the central directory: " + entry.name);
        }
        entry.crc32 = crc;
        entry.mtimeUnix = *extras.mtimeUnix;
        DosDateTime expectedStamp = dosDateTimeFromUnix(entry.mtimeUnix);
        if (stamp.date != expectedStamp.date || stamp.time != expectedStamp.time) {
            throw ArchiveFormatError("DOS timestamp disagrees with the extended timestamp in " + entry.name);
        }
        entry.isDirectory = entry.name.back() == '/';
        entry.hasDataDescriptor = (flags & FlagDataDescriptor) != 0;
        const std::uint32_t expectedAttributes = entry.isDirectory ? ((0040755u << 16) | 0x10u) : (0100644u << 16);
        if (externalAttributes != expectedAttributes || entry.hasDataDescriptor == entry.isDirectory
            || (entry.isDirectory && (entry.size != 0 || entry.crc32 != 0))) {
            throw ArchiveFormatError("central directory entry attributes are inconsistent: " + entry.name);
        }
        entries.push_back(std::move(entry));
    }
    if (pos != centralDirectorySize) {
        throw ArchiveFormatError("central directory size does not match its entries");
    }

    Zip64Reader reader(file, layout, std::move(entries));
    const std::size_t commentAt = *eocdInTail + EndOfCentralDirectorySize;
    reader.m_endComment.assign(reinterpret_cast<const char *>(tail.data()) + commentAt, tail.size() - commentAt);
    return reader;
}

std::optional<std::size_t> Zip64Reader::findEntry(std::string_view name) const
{
    auto it = m_indexByName.find(std::string(name));
    if (it == m_indexByName.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::uint64_t Zip64Reader::dataOffset(std::size_t index) const
{
    const CentralEntry &entry = m_entries.at(index);
    if (m_dataOffsets[index]) {
        return *m_dataOffsets[index];
    }
    const std::vector<std::byte> header = readRange(*m_file, entry.localHeaderOffset, LocalFileHeaderSize);
    const std::uint64_t offset = checkedDataOffset(entry, header, [&](std::uint16_t nameLength) {
        return readRange(*m_file, entry.localHeaderOffset + LocalFileHeaderSize, nameLength);
    });
    m_dataOffsets[index] = offset;
    return offset;
}

std::uint64_t Zip64Reader::checkedDataOffset(const CentralEntry &entry, std::span<const std::byte> header,
                                             const std::function<std::vector<std::byte>(std::uint16_t)> &readName) const
{
    if (readU32(header, 0) != LocalFileHeaderSignature) {
        throw ArchiveFormatError("bad local header signature for " + entry.name);
    }
    const std::uint16_t expectedFlags =
        static_cast<std::uint16_t>(FlagUtf8Names | (entry.hasDataDescriptor ? FlagDataDescriptor : 0));
    // Local headers carry zeros for CRC and sizes (data descriptor) and a
    // fixed extra-field layout: 16-byte zip64 placeholder + 5-byte
    // timestamp for files, timestamp only for directories.
    const std::uint16_t expectedExtraLength = entry.isDirectory ? 9 : 29;
    DosDateTime stamp{readU16(header, 12), readU16(header, 10)};
    DosDateTime expectedStamp = dosDateTimeFromUnix(entry.mtimeUnix);
    // The local header must agree with the central directory, method
    // included -- a mismatch there is how a reader is tricked into
    // interpreting bytes one way while a tool interprets them another.
    if (readU16(header, 4) != VersionNeeded || readU16(header, 6) != expectedFlags || readU16(header, 8) != entry.method
        || readU32(header, 14) != 0 || readU32(header, 18) != 0 || readU32(header, 22) != 0
        || readU16(header, 28) != expectedExtraLength || stamp.date != expectedStamp.date || stamp.time != expectedStamp.time) {
        throw ArchiveFormatError("local header fields disagree with the central directory for " + entry.name);
    }
    std::uint16_t nameLength = readU16(header, 26);
    std::uint16_t extraLength = readU16(header, 28);
    std::uint64_t offset = entry.localHeaderOffset + LocalFileHeaderSize + nameLength + extraLength;
    if (offset > m_layout.centralDirectoryOffset || entry.compressedSize > m_layout.centralDirectoryOffset - offset) {
        throw ArchiveFormatError("entry data runs into the central directory: " + entry.name);
    }
    if (nameLength != entry.name.size()) {
        throw ArchiveFormatError("local header name length differs from the central directory for " + entry.name);
    }
    const std::vector<std::byte> localName = readName(nameLength);
    if (std::string_view(reinterpret_cast<const char *>(localName.data()), localName.size()) != entry.name) {
        throw ArchiveFormatError("local header name differs from the central directory for " + entry.name);
    }
    return offset;
}

void Zip64Reader::prefetchLocalHeaders(std::vector<std::size_t> indices, std::size_t chunkBytes,
                                       const std::function<bool()> &stop) const
{
    std::erase_if(indices, [&](std::size_t i) { return i >= m_entries.size() || m_dataOffsets[i].has_value(); });
    std::sort(indices.begin(), indices.end(), [&](std::size_t a, std::size_t b) {
        return m_entries[a].localHeaderOffset < m_entries[b].localHeaderOffset;
    });
    // Everything a header check reads lies before the central directory.
    // A header that would reach past it is left to dataOffset, which
    // reads it the old way and fails as it always did.
    const std::uint64_t limit = m_layout.centralDirectoryOffset;
    auto headerEnd = [&](std::size_t i) -> std::optional<std::uint64_t> {
        const CentralEntry &entry = m_entries[i];
        const std::uint64_t length = LocalFileHeaderSize + entry.name.size();
        if (entry.localHeaderOffset > limit || length > limit - entry.localHeaderOffset) {
            return std::nullopt;
        }
        return entry.localHeaderOffset + length;
    };
    // Headers further apart than this are read separately: the bytes
    // between them (the entries' data) would be read for nothing. Fixed,
    // not a share of chunkBytes: a stick's ANLZ tree is thousands of
    // 20 KB - 1 MB files, and a gap of a megabyte would read nearly all of
    // their data just to check their headers. 16 KiB measured as fast as
    // 64 KiB on real backups, uncached, and leaves the small .DAT files
    // unread too.
    const std::uint64_t maxGap = HeaderReadMaxGapBytes;
    std::vector<std::byte> buffer;
    std::size_t first = 0;
    while (first < indices.size()) {
        if (stop && stop()) {
            return;
        }
        const std::optional<std::uint64_t> firstEnd = headerEnd(indices[first]);
        if (!firstEnd) {
            ++first;
            continue;
        }
        const std::uint64_t start = m_entries[indices[first]].localHeaderOffset;
        std::uint64_t end = *firstEnd;
        std::size_t last = first + 1;
        for (; last < indices.size(); ++last) {
            const std::optional<std::uint64_t> nextEnd = headerEnd(indices[last]);
            const std::uint64_t nextStart = m_entries[indices[last]].localHeaderOffset;
            if (!nextEnd || *nextEnd - start > chunkBytes || (nextStart > end && nextStart - end > maxGap)) {
                break;
            }
            end = std::max(end, *nextEnd);
        }
        buffer.resize(static_cast<std::size_t>(end - start));
        try {
            m_file->readAt(start, buffer);
        } catch (const ArchiveIoError &) {
            // The read spans entry data the old walk never touched (the
            // gaps between headers). A bad sector there must not fail a
            // check that only reads headers: these entries are left to
            // dataOffset, which reads just their header bytes, as before.
            first = last;
            continue;
        }
        for (std::size_t k = first; k < last; ++k) {
            const CentralEntry &entry = m_entries[indices[k]];
            const std::size_t at = static_cast<std::size_t>(entry.localHeaderOffset - start);
            const std::span<const std::byte> header(buffer.data() + at, LocalFileHeaderSize);
            try {
                // The name is asked for only once its length equals the
                // central directory's, and the read covers that much.
                m_dataOffsets[indices[k]] = checkedDataOffset(entry, header, [&](std::uint16_t nameLength) {
                    const std::size_t nameAt = at + LocalFileHeaderSize;
                    return std::vector<std::byte>(buffer.begin() + static_cast<std::ptrdiff_t>(nameAt),
                                                  buffer.begin() + static_cast<std::ptrdiff_t>(nameAt + nameLength));
                });
            } catch (const ArchiveFormatError &) {
                // Left unfilled: dataOffset reads this header again and
                // throws the same error when the caller reaches it.
            }
        }
        first = last;
    }
}

bool Zip64Reader::verifyDataDescriptor(std::size_t index) const
{
    const CentralEntry &entry = m_entries.at(index);
    if (!entry.hasDataDescriptor) {
        return true;
    }
    std::uint64_t at = dataOffset(index) + entry.compressedSize;
    if (at + DataDescriptorSize > m_layout.centralDirectoryOffset) {
        return false;
    }
    std::vector<std::byte> descriptor = readRange(*m_file, at, DataDescriptorSize);
    return readU32(descriptor, 0) == DataDescriptorSignature && readU32(descriptor, 4) == entry.crc32
           && readU64(descriptor, 8) == entry.compressedSize && readU64(descriptor, 16) == entry.size;
}

std::uint64_t Zip64Reader::footprint(std::size_t index) const
{
    const CentralEntry &entry = m_entries.at(index);
    std::uint64_t headerBytes = dataOffset(index) - entry.localHeaderOffset;
    return headerBytes + entry.compressedSize + (entry.hasDataDescriptor ? DataDescriptorSize : 0);
}

void Zip64Reader::readEntry(std::size_t index, const std::function<void(std::span<const std::byte>)> &sink,
                            std::size_t chunkSize) const
{
    const CentralEntry &entry = m_entries.at(index);
    std::uint64_t offset = dataOffset(index);
    std::uint64_t remaining = entry.compressedSize;
    std::vector<std::byte> buffer(
        static_cast<std::size_t>(std::min<std::uint64_t>(chunkSize, std::max<std::uint64_t>(remaining, 1))));

    if (entry.method == MethodStore) {
        while (remaining > 0) {
            std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
            std::span<std::byte> piece(buffer.data(), take);
            m_file->readAt(offset, piece);
            sink(piece);
            offset += take;
            remaining -= take;
        }
        return;
    }

    // Deflated: the sink still sees the original bytes, so restore, the
    // CRC check and the manifest comparison all stay as they were.
    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
        throw ArchiveFormatError("could not start inflate for " + entry.name);
    }
    struct StreamGuard
    {
        z_stream *s;
        ~StreamGuard() { inflateEnd(s); }
    } guard{&stream};

    std::vector<std::byte> out(1u << 16);
    std::uint64_t produced = 0;
    bool ended = false;
    while (!ended) {
        if (remaining == 0 && stream.avail_in == 0) {
            throw ArchiveFormatError("deflated entry ended early: " + entry.name);
        }
        std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        if (take > 0) {
            m_file->readAt(offset, std::span<std::byte>(buffer.data(), take));
            offset += take;
            remaining -= take;
            stream.next_in = reinterpret_cast<Bytef *>(buffer.data());
            stream.avail_in = static_cast<uInt>(take);
        }
        do {
            stream.next_out = reinterpret_cast<Bytef *>(out.data());
            stream.avail_out = static_cast<uInt>(out.size());
            const int rc = inflate(&stream, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
                throw ArchiveFormatError("corrupt deflate stream in " + entry.name);
            }
            const std::size_t got = out.size() - stream.avail_out;
            if (got > 0) {
                sink(std::span<const std::byte>(out.data(), got));
                produced += got;
            }
            if (rc == Z_STREAM_END) {
                ended = true;
                break;
            }
            if (rc == Z_BUF_ERROR && got == 0) {
                break;  // needs more input
            }
        } while (stream.avail_out == 0);
    }
    if (produced != entry.size) {
        throw ArchiveFormatError("deflated entry has the wrong length: " + entry.name);
    }
}

std::string Zip64Reader::readEntryToString(std::size_t index) const
{
    const CentralEntry &entry = m_entries.at(index);
    std::string out;
    out.reserve(static_cast<std::size_t>(entry.size));
    std::uint32_t crc = 0;
    readEntry(index, [&out, &crc](std::span<const std::byte> piece) {
        crc = static_cast<std::uint32_t>(
            ::crc32(crc, reinterpret_cast<const Bytef *>(piece.data()), static_cast<uInt>(piece.size())));
        out.append(reinterpret_cast<const char *>(piece.data()), piece.size());
    });
    if (crc != entry.crc32) {
        throw ArchiveFormatError("CRC mismatch in " + entry.name);
    }
    return out;
}

std::string Zip64Reader::readEntryToStringUnchecked(std::size_t index) const
{
    const CentralEntry &entry = m_entries.at(index);
    std::string out;
    out.reserve(static_cast<std::size_t>(entry.size));
    readEntry(index, [&out](std::span<const std::byte> piece) {
        out.append(reinterpret_cast<const char *>(piece.data()), piece.size());
    });
    return out;
}

std::size_t Zip64Reader::readEntryData(std::size_t index, std::span<std::byte> out, std::uint64_t offset) const
{
    const CentralEntry &entry = m_entries.at(index);
    // A deflated entry's raw bytes are compressed, not the file's header,
    // so there is nothing to read here: 0, and the caller must not look
    // at `out` at all.
    if (entry.method != MethodStore) {
        return 0;
    }
    // Never read past the entry's own data: a short entry must not pull in
    // the next entry's bytes (or the central directory's) to fill `out`.
    const std::uint64_t size = std::min(entry.size, entry.compressedSize);
    const std::size_t take =
        static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), size - std::min(offset, size)));
    if (take == 0) {
        return 0;
    }
    m_file->readAt(dataOffset(index) + offset, out.subspan(0, take));
    return take;
}

bool Zip64Reader::verifyCrc(std::size_t index) const
{
    std::uint32_t crc = 0;
    readEntry(index, [&crc](std::span<const std::byte> piece) {
        crc = static_cast<std::uint32_t>(
            ::crc32(crc, reinterpret_cast<const Bytef *>(piece.data()), static_cast<uInt>(piece.size())));
    });
    return crc == m_entries.at(index).crc32;
}

}  // namespace seabass::infrastructure::stick_backup
