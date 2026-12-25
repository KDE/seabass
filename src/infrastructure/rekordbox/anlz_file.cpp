// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/paths/file_times.hpp"

#include <filesystem>
#include <fstream>
#include <cstdint>
#include <stdexcept>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/work_counters.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace fs = std::filesystem;

namespace
{

// Validates the section-level framing of a full ANLZ file's raw bytes
// (magic, len_file consistency, len_header bounds, well-formed section
// headers) without building an AnlzFile from it -- shared by readRaw()
// (validating what was read from disk) and writeRaw() (validating what
// this class is about to write, before it ever reaches disk, so a bug
// in this class producing a broken file can never get that far).
void validateAnlzBytes(const std::string &data, const std::string &context)
{
    if (data.size() < 12 || data.substr(0, 4) != "PMAI") {
        throw std::runtime_error(context + " is not an ANLZ file (bad magic)");
    }
    uint32_t lenHeader = readU32BE(data, 4);
    uint32_t lenFile = readU32BE(data, 8);
    if (lenFile != data.size()) {
        throw std::runtime_error(context + ": len_file (" + std::to_string(lenFile) +
                                  ") doesn't match actual file size (" + std::to_string(data.size()) + ")");
    }
    if (lenHeader > data.size()) {
        throw std::runtime_error(context + ": len_header is larger than the file");
    }

    size_t pos = lenHeader;
    while (pos < data.size()) {
        if (pos + 12 > data.size()) {
            throw std::runtime_error(context + ": truncated section header at offset " + std::to_string(pos));
        }
        uint32_t lenTag = readU32BE(data, pos + 8);
        // Widened: size_t is 32 bits on a 32-bit build, and both of
        // these come out of the file, so the sum can wrap there and pass
        // a check written to stop exactly that. Free here, and the same
        // shape as the wrap found in obfuscatePathSection (768e7338).
        if (lenTag < 12 || static_cast<std::uint64_t>(pos) + lenTag > data.size()) {
            throw std::runtime_error(context + ": invalid section length at offset " + std::to_string(pos));
        }
        pos += lenTag;
    }
}

}  // namespace

AnlzFile AnlzFile::readRaw(const std::string &path)
{
    std::ifstream ifs(pathFromUtf8(path), std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + path);
    }
    std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    WorkCounters::instance().noteAnalysisFileRead();
    AnlzFile result = fromBytes(data, path);

    result.m_sourcePath = path;
    std::error_code ec;
    result.m_sourceFileSize = fs::file_size(pathFromUtf8(path), ec);
    result.m_sourceMtime = seabass::infrastructure::lastWriteTime(pathFromUtf8(path), ec);
    return result;
}

AnlzFile AnlzFile::fromBytes(const std::string &data, const std::string &context)
{
    validateAnlzBytes(data, context);

    uint32_t lenHeader = readU32BE(data, 4);

    AnlzFile result;
    result.headerBytes = data.substr(0, lenHeader);

    size_t pos = lenHeader;
    while (pos < data.size()) {
        uint32_t fourcc = readU32BE(data, pos);
        uint32_t lenTag = readU32BE(data, pos + 8);
        result.sections.push_back({fourcc, data.substr(pos, lenTag)});
        pos += lenTag;
    }
    return result;
}

std::string AnlzFile::toBytes() const
{
    std::string out = headerBytes;
    for (const auto &section : sections) {
        out += section.rawBytes;
    }
    writeU32BE(out, 8, static_cast<uint32_t>(out.size()));
    return out;
}

void AnlzFile::writeRaw(const std::string &path) const
{
    write(path, true);
}

void AnlzFile::writeRawDirectoryLater(const std::string &path) const
{
    write(path, false);
}

void AnlzFile::write(const std::string &path, bool flushDirectory) const
{
    // Staleness check: only meaningful when writing back to the same
    // path this instance was read from -- if the file changed on disk
    // in the meantime, something else touched it and this in-memory
    // copy is no longer a safe base to overwrite it with.
    if (!m_sourcePath.empty() && path == m_sourcePath) {
        std::error_code ec;
        auto currentSize = fs::file_size(pathFromUtf8(path), ec);
        auto currentMtime = seabass::infrastructure::lastWriteTime(pathFromUtf8(path), ec);
        if (ec || currentSize != m_sourceFileSize || currentMtime != m_sourceMtime) {
            throw std::runtime_error(path + " changed on disk since it was read: refusing to overwrite it with a stale copy");
        }
    }

    const std::string out = toBytes();

    // A bug in this class producing a broken file must never reach
    // disk -- confirm the reassembled bytes are still a valid ANLZ file
    // before writing them anywhere.
    validateAnlzBytes(out, path);

    const bool written = flushDirectory ? infrastructure::writeFileDurablyAtomic(path, out)
                                        : infrastructure::writeFileDurablyAtomicDirectoryLater(path, out);
    if (!written) {
        throw std::runtime_error("failed to durably write " + path + infrastructure::lastReplaceNote());
    }
}

}  // namespace seabass::infrastructure::rekordbox
