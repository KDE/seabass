// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_file.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <span>
#include <stdexcept>
#include <system_error>

#include <zlib.h>

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/stale_leftovers.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// Left free beside an extract.
constexpr std::uint64_t ExtractSpaceMargin = 8u << 20;

// The mid-stream hold of holdExtractsMidStreamForTesting(): a cheap
// atomic read per chunk, and a park until released when a test holds it.
std::atomic<bool> extractHeld{false};
std::mutex extractHoldMutex;
std::condition_variable extractHoldCv;

void waitWhileExtractHeld()
{
    std::unique_lock<std::mutex> lock(extractHoldMutex);
    extractHoldCv.wait(lock, [] { return !extractHeld.load(); });
}

// The entry file name's extension (".mp3"), when it is short and ASCII;
// empty otherwise: all an extract's file name keeps of it, for decoders to
// recognise. A long name would pass the 255-byte file name limit.
std::string shortAsciiExtensionOf(const std::string &entryName)
{
    const auto slash = entryName.find_last_of('/');
    const std::string fileName = slash == std::string::npos ? entryName : entryName.substr(slash + 1);
    const auto dot = fileName.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == fileName.size()) {
        return {};
    }
    const std::string ext = fileName.substr(dot);
    if (ext.size() > 8) {
        return {};
    }
    for (const char c : ext) {
        if (static_cast<unsigned char>(c) >= 0x80) {
            return {};
        }
    }
    return ext;
}

// Finds the entry `name` in the archive `archivePath`, filling the
// reader's offset slot under the archive's shared read mutex (the read
// itself then needs no lock). Nullopt when the archive will not open,
// holds no such file entry, or the entry's header is damaged: asked on the
// GUI thread, so never an exception.
std::optional<std::size_t> findEntry(const std::string &archivePath, const std::string &name,
                                     std::shared_ptr<const rekordbox::SharedArchiveReader> &sharedOut)
{
    const auto shared = rekordbox::sharedArchiveReaderFor(archivePath);
    if (!shared) {
        return std::nullopt;
    }
    try {
        std::lock_guard<std::mutex> lock(*shared->readMutex);
        const auto index = shared->reader->findEntry(name);
        if (!index || shared->reader->entries()[*index].isDirectory) {
            return std::nullopt;
        }
        shared->reader->dataOffset(*index);
        sharedOut = shared;
        return index;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// The entry named `name` in `archive`, as a BrowsedBackupEntry.
std::optional<BrowsedBackupEntry> entryNamed(const fs::path &archive, const std::string &name)
{
    std::shared_ptr<const rekordbox::SharedArchiveReader> shared;
    const auto index = findEntry(pathToUtf8(archive), name, shared);
    if (!index) {
        return std::nullopt;
    }
    const stick_backup::CentralEntry &entry = shared->reader->entries()[*index];
    BrowsedBackupEntry found;
    found.archivePath = archive;
    found.entryName = name;
    found.size = entry.size;
    found.mtimeUnix = entry.mtimeUnix;
    std::error_code ec;
    if (const auto stamp = fs::last_write_time(archive, ec); !ec) {
        found.archiveMtimeUnix =
            std::chrono::duration_cast<std::chrono::seconds>(toSystemClock(stamp).time_since_epoch()).count();
    }
    return found;
}

}  // namespace

std::optional<BrowsedBackupRoot> BrowsedBackupRoot::atOrAbove(const fs::path &path)
{
    // Walk up to the directory carrying the browsed-backup marker: the
    // cache root. Any depth below it works, so artwork under
    // PIONEER/Artwork/... and audio under Contents/... both resolve.
    for (fs::path dir = path; !dir.empty(); dir = dir.parent_path()) {
        if (isBrowsedBackupRoot(dir)) {
            const auto archive = browsedBackupArchive(dir);
            if (!archive) {
                return std::nullopt;
            }
            return BrowsedBackupRoot(dir, *archive);
        }
        if (dir == dir.root_path()) {
            break;
        }
    }
    return std::nullopt;
}

std::optional<BrowsedBackupEntry> BrowsedBackupRoot::entryFor(const fs::path &path) const
{
    std::error_code ec;
    const std::string name = pathToGenericUtf8(fs::relative(path, m_root, ec));
    if (ec || name.empty() || name.starts_with("..")) {
        return std::nullopt;
    }
    return entryNamed(m_archive, name);
}

std::optional<BrowsedBackupEntry> browsedBackupEntryFor(const fs::path &path)
{
    if (path.empty()) {
        return std::nullopt;
    }
    const auto root = BrowsedBackupRoot::atOrAbove(path.parent_path());
    if (!root) {
        return std::nullopt;
    }
    return root->entryFor(path);
}

std::optional<std::string> readBrowsedBackupFile(const BrowsedBackupEntry &entry)
{
    std::shared_ptr<const rekordbox::SharedArchiveReader> shared;
    const auto index = findEntry(pathToUtf8(entry.archivePath), entry.entryName, shared);
    if (!index) {
        return std::nullopt;
    }
    try {
        return shared->reader->readEntryToString(*index);
    } catch (const std::exception &) {
        // A damaged entry reads as "not available", the same as a missing
        // one -- never as a hang or a crash.
        return std::nullopt;
    }
}

std::optional<std::string> readBrowsedBackupFileRange(const BrowsedBackupEntry &entry, std::uint64_t offset,
                                                      std::size_t maxBytes)
{
    std::shared_ptr<const rekordbox::SharedArchiveReader> shared;
    const auto index = findEntry(pathToUtf8(entry.archivePath), entry.entryName, shared);
    if (!index) {
        return std::nullopt;
    }
    const stick_backup::CentralEntry &found = shared->reader->entries()[*index];
    if (offset >= found.size || maxBytes == 0) {
        return std::string();
    }
    const std::size_t wanted = static_cast<std::size_t>(std::min<std::uint64_t>(maxBytes, found.size - offset));
    struct StopReading
    {
    };
    std::string bytes;
    try {
        if (found.method == stick_backup::zip::MethodStore) {
            bytes.resize(wanted);
            bytes.resize(shared->reader->readEntryData(
                *index, std::as_writable_bytes(std::span<char>(bytes.data(), bytes.size())), offset));
            return bytes;
        }
        std::uint64_t skip = offset;
        shared->reader->readEntry(
            *index,
            [&](std::span<const std::byte> piece) {
                const std::size_t skipped = static_cast<std::size_t>(std::min<std::uint64_t>(skip, piece.size()));
                skip -= skipped;
                piece = piece.subspan(skipped);
                bytes.append(reinterpret_cast<const char *>(piece.data()),
                             std::min(piece.size(), wanted - bytes.size()));
                if (bytes.size() == wanted) {
                    throw StopReading{};
                }
            },
            1u << 16);
    } catch (const StopReading &) {
        return bytes;
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return bytes;
}

std::string browsedBackupAudioUnreadableMessage()
{
    return "this track's audio is damaged in the backup, or the backup cannot be read";
}

BrowsedBackupExtract extractBrowsedBackupFile(const BrowsedBackupEntry &entry,
                                              const application::CancellationToken &cancel,
                                              const std::shared_ptr<BrowsedBackupExtractFlight> &flight)
{
    const std::string unreadable = browsedBackupAudioUnreadableMessage();
    std::shared_ptr<const rekordbox::SharedArchiveReader> shared;
    const auto index = findEntry(pathToUtf8(entry.archivePath), entry.entryName, shared);
    if (!index) {
        throw std::runtime_error(unreadable);
    }
    const stick_backup::CentralEntry &central = shared->reader->entries()[*index];
    const fs::path dir = paths::localExtractsDir();
    const std::string unwritable = "could not write this track's audio to " + pathToUtf8(dir);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        throw std::runtime_error(unwritable);
    }
    backup::requireFreeSpace(dir, entry.size + ExtractSpaceMargin, "to play this track");

    static std::atomic<std::uint64_t> serial{0};
    const std::string name =
        ownNameStart(ExtractFilePrefix) + std::to_string(serial++) + shortAsciiExtensionOf(entry.entryName);
    // However this ends, the files go with it unless `keep` is set.
    struct Files
    {
        fs::path out;
        fs::path partial;
        std::shared_ptr<BrowsedBackupExtractFlight> flight;
        bool keep = false;

        ~Files()
        {
            if (keep) {
                return;
            }
            std::error_code removeEc;
            fs::remove(partial, removeEc);
            fs::remove(out, removeEc);
            if (flight) {
                std::lock_guard<std::mutex> lock(flight->mutex);
                flight->files.clear();
            }
        }
    } files{dir / pathFromUtf8(name), dir / pathFromUtf8(name + ".part"), flight};
    if (flight) {
        std::lock_guard<std::mutex> lock(flight->mutex);
        flight->files.insert(files.partial);
    }

    // Stopped from inside the unpack when the entry unpacks past the
    // length it claims: the extract never grows past that, whatever the
    // stream holds (a compressed entry claiming 1 byte must not leave a
    // huge file past the free-space check).
    struct StopUnpacking
    {
    };
    bool damaged = false;
    {
        std::ofstream stream(files.partial, std::ios::binary | std::ios::trunc);
        uLong crc = crc32(0, nullptr, 0);
        std::uint64_t written = 0;
        // Set when the archive's own data broke mid-entry: what unpacked
        // before that is kept (below), what did not is not.
        bool unpackStopped = false;
        // Set when the entry unpacks past the length it claims: a wrong
        // length, damage like a wrong CRC.
        bool lengthWrong = false;
        try {
            shared->reader->readEntry(*index, [&](std::span<const std::byte> piece) {
                cancel.throwIfCancelled();
                if (written >= central.size) {
                    lengthWrong = true;
                    throw StopUnpacking{};
                }
                const std::size_t accepted =
                    static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), central.size - written));
                crc = crc32(crc, reinterpret_cast<const Bytef *>(piece.data()), static_cast<uInt>(accepted));
                stream.write(reinterpret_cast<const char *>(piece.data()),
                             static_cast<std::streamsize>(accepted));
                if (!stream) {
                    throw std::runtime_error(unwritable);
                }
                written += accepted;
                if (accepted < piece.size()) {
                    lengthWrong = true;
                    throw StopUnpacking{};
                }
                if (extractHeld.load()) {
                    // The partial's first chunk is on disk before parking.
                    stream.flush();
                    waitWhileExtractHeld();
                }
            });
        } catch (const StopUnpacking &) {
            // The wrong length is already noted.
        } catch (const stick_backup::ArchiveFormatError &) {
            unpackStopped = true;
        } catch (const stick_backup::ArchiveIoError &) {
            // The backup itself cannot be read (its drive unplugged
            // mid-extract): not damage. Refuse with the message this had
            // before a damaged entry was played; the part goes with it.
            throw std::runtime_error(unreadable);
        }
        stream.close();
        if (!stream) {
            // The disk filled at the last flush: refused, not warned about.
            throw std::runtime_error(unwritable);
        }
        // The archive's CRC over what unpacked. Nothing readable at all is
        // the unreadable case, refused; the full length, or as far as it
        // went with at least some bytes, is kept and played with a warning
        // (#226): a damaged entry is not a missing one. Only a wrong CRC,
        // a wrong length or a broken compressed stream counts as damage.
        const bool intact = !unpackStopped && !lengthWrong && crc == central.crc32;
        if (!intact) {
            if (written == 0) {
                throw std::runtime_error(unreadable);
            }
            damaged = true;
        }
    }
    fs::rename(files.partial, files.out, ec);
    if (ec) {
        throw std::runtime_error(unwritable);
    }
    // The last check, under the flight's mutex together with the
    // canceller's flag: a cancel that lands after this still finds the
    // file registered, for the canceller to remove.
    bool cancelled = cancel.cancelled();
    if (flight) {
        std::lock_guard<std::mutex> lock(flight->mutex);
        flight->files = {files.out};
        cancelled = cancelled || flight->cancelled;
    }
    if (cancelled) {
        throw application::OperationCancelled();
    }
    files.keep = true;
    return {files.out, damaged};
}

void holdExtractsMidStreamForTesting(bool hold)
{
    {
        std::lock_guard<std::mutex> lock(extractHoldMutex);
        extractHeld.store(hold);
    }
    extractHoldCv.notify_all();
}

void removeStaleBrowsedBackupExtracts() noexcept
{
    try {
        removeStaleEntries(
            paths::localExtractsDir(),
            [](const fs::directory_entry &, const std::string &name) {
                return ownerIsGone(name.substr(0, name.find('.')), ExtractFilePrefix);
            },
            [](const fs::path &path, std::error_code &ec) { fs::remove(path, ec); });
    } catch (...) {
        // No home folder to name: nothing to sweep.
    }
}

}  // namespace seabass::infrastructure::local
