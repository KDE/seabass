// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/archive_updater.hpp"

#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "infrastructure/stick_backup/backup_bench_hooks.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::stick_backup
{

ArchiveUpdater::ArchiveUpdater(ArchiveFile &archive, ArchiveFile &journalFile, std::vector<CentralEntry> carriedEntries,
                               std::uint64_t priorEocdOffset, std::size_t chunkSize)
    : m_archive(archive), m_journal(journalFile), m_writer(archive, std::move(carriedEntries)),
      m_carriedCount(m_writer.entries().size()), m_chunkSize(chunkSize)
{
    m_record.preLength = archive.size();
    m_record.preEocdOffset = priorEocdOffset;
    if (m_record.preLength > 0 && m_record.preEocdOffset == 0) {
        throw std::logic_error("ArchiveUpdater: an existing archive needs its EOCD offset");
    }
    if (m_record.preLength == 0 && m_carriedCount > 0) {
        throw std::logic_error("ArchiveUpdater: carried entries without an existing archive");
    }
}

void ArchiveUpdater::requireBegun() const
{
    if (m_state != State::Begun) {
        throw std::logic_error("ArchiveUpdater: operation requires begin() and no commit()/abort() yet");
    }
}

void ArchiveUpdater::begin()
{
    if (m_state != State::Created) {
        throw std::logic_error("ArchiveUpdater::begin() called twice");
    }
    journal::write(m_journal, m_record);
    m_state = State::Begun;
}

std::optional<ArchiveUpdater::AppendedEntry> ArchiveUpdater::appendFile(const std::string &name, std::int64_t mtimeUnix,
                                                                        EntrySource &source,
                                                                        application::CancellationToken cancel,
                                                                        const std::function<void(std::uint64_t)> &progress)
{
    requireBegun();
    if (cancel.cancelled()) {
        return std::nullopt;
    }
    Zip64Writer::EntrySink sink = m_writer.beginFile(name, mtimeUnix);
    // Only the first file finds it empty. Of the bytes in it only the `got`
    // just read are this file's; the rest may still be another's.
    m_copyBuffer.resize(m_chunkSize);
    while (true) {
        const auto readStart = benchStart();
        std::size_t got = source.read(m_copyBuffer);
        benchAdd(&BackupStepTimes::read, readStart);
        if (got == 0) {
            break;
        }
        sink.write(std::span<const std::byte>(m_copyBuffer.data(), got));
        if (progress) {
            progress(sink.bytesWritten());
        }
        if (cancel.cancelled()) {
            return std::nullopt;  // sink dies unfinished: bytes stay as dead space
        }
    }
    AppendedEntry result;
    result.entry = sink.finish();
    result.sha256 = sink.sha256();
    if (BackupStepTimes *times = backupStepTimesForBench) {
        ++times->entries;
        times->bytes += result.entry.size;
        if (result.entry.size >= (1u << 20)) {
            ++times->bigEntries;
            times->bigBytes += result.entry.size;
        }
    }
    return result;
}

ArchiveUpdater::AppendedEntry ArchiveUpdater::appendFromMemory(const std::string &name, std::int64_t mtimeUnix,
                                                               std::span<const std::byte> content)
{
    requireBegun();
    AppendedEntry result;
    result.entry = m_writer.addFileFromMemory(name, mtimeUnix, content, &result.sha256);
    return result;
}

void ArchiveUpdater::releaseHashThread()
{
    m_writer.releaseHashThread();
    m_copyBuffer = std::vector<std::byte>();
}

CentralEntry ArchiveUpdater::appendDirectory(const std::string &name, std::int64_t mtimeUnix)
{
    requireBegun();
    return m_writer.addDirectory(name, mtimeUnix);
}

void ArchiveUpdater::forgetLastEntries(std::size_t count)
{
    requireBegun();
    m_writer.forgetLastEntries(count);
}

void ArchiveUpdater::forgetEntries(const std::set<std::string> &names)
{
    requireBegun();
    m_writer.forgetEntries(names);
}

void ArchiveUpdater::returnTo(const Mark &mark, const std::vector<CentralEntry> &carried)
{
    requireBegun();
    if (mark.length < m_record.preLength || mark.length > m_archive.size()) {
        throw std::logic_error("ArchiveUpdater::returnTo(): not a point of this update");
    }
    m_writer.forgetLastEntries(m_writer.newEntryCount() - mark.newEntries);
    if (m_archive.size() > mark.length) {
        m_archive.truncate(mark.length);
        m_archive.barrier();
    }
    m_writer.carryAlso(carried);
    m_carriedCount += carried.size();
}

ArchiveUpdater::CommitResult ArchiveUpdater::commit(const BackupManifest &manifest, std::string_view endComment)
{
    requireBegun();
    // Barrier 1: every entry's bytes are on the medium before anything
    // that could make a reader look at them exists.
    auto step = benchStart();
    m_archive.barrier();
    benchAdd(&BackupStepTimes::commitBarriers, step);

    CommitResult result;
    step = benchStart();
    result.boundaries = m_writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix, endComment);
    benchAdd(&BackupStepTimes::commitCentralDirectory, step);
    // Barrier 2: the new trailer is durable; from here on the file reads
    // as the new archive.
    step = benchStart();
    m_archive.barrier();
    benchAdd(&BackupStepTimes::commitBarriers, step);

    std::string error;
    step = benchStart();
    const bool verified = verifyArchiveTail(m_archive, m_record.preLength, &error);
    benchAdd(&BackupStepTimes::commitVerify, step);
    if (!verified) {
        // Journal stays: the next open rolls this generation back, or, for a first backup that still opens, keeps it
        // and names its damaged entries (recoverOnOpen), which the next backup reads from the stick again.
        throw ArchiveFormatError("archive did not verify after commit: " + error);
    }
    journal::clear(m_journal);
    result.bytesAppended = m_archive.size() - m_record.preLength;
    m_state = State::Committed;
    return result;
}

void ArchiveUpdater::abort()
{
    requireBegun();
    m_archive.truncate(m_record.preLength);
    m_archive.barrier();
    journal::clear(m_journal);
    m_state = State::Aborted;
}

bool verifyArchiveTail(const ArchiveFile &archive, std::uint64_t fromOffset, std::string *error,
                       const application::CancellationToken *cancel, std::vector<std::string> *damagedEntries,
                       bool *manifestAgrees)
{
    auto fail = [error](std::string message) {
        if (error != nullptr) {
            *error = std::move(message);
        }
        return false;
    };
    std::string openError;
    std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(archive, &openError);
    if (!reader) {
        return fail(openError);
    }
    std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
    if (!manifestIndex) {
        return fail("no manifest entry");
    }
    if (!oldBackupPath()) {
        // The entries checked by header alone (all of them carried, in an
        // incremental backup) have their headers read in a few large
        // sequential reads up front, not two small reads each in the loop
        // below. The loop still asks dataOffset for every entry, in the
        // same order: a header that failed here fails there, with the
        // same message, and cancel and CRC failures come where they did.
        std::vector<std::size_t> headerOnly;
        for (std::size_t i = 0; i < reader->entries().size(); ++i) {
            const CentralEntry &entry = reader->entries()[i];
            if (entry.isDirectory || entry.localHeaderOffset < fromOffset) {
                headerOnly.push_back(i);
            }
        }
        reader->prefetchLocalHeaders(std::move(headerOnly), Zip64Reader::HeaderReadChunkBytes,
                                     [cancel] { return cancel != nullptr && cancel->cancelled(); });
    }
    // Entry-level damage is collected, not failed on at once: a caller
    // that wants to know which entries are damaged gets them all, while
    // the answer and the first message stay what a fail-on-first gave.
    std::vector<std::string> damaged;
    std::string firstFailure;
    for (std::size_t i = 0; i < reader->entries().size(); ++i) {
        const CentralEntry &entry = reader->entries()[i];
        if (cancel != nullptr && cancel->cancelled()) {
            return fail("cancelled");
        }
        try {
            // Every entry's local header is checked against its CD record
            // (cheap, no data read): the CD is rewritten on every update,
            // so a carried entry's record is new bytes too.
            reader->dataOffset(i);
            if (entry.isDirectory || entry.localHeaderOffset < fromOffset) {
                continue;
            }
            if (!reader->verifyCrc(i)) {
                damaged.push_back(entry.name);
                if (firstFailure.empty()) {
                    firstFailure = "CRC mismatch in " + entry.name;
                }
                continue;
            }
            if (!reader->verifyDataDescriptor(i)) {
                damaged.push_back(entry.name);
                if (firstFailure.empty()) {
                    firstFailure = "data descriptor mismatch in " + entry.name;
                }
                continue;
            }
        } catch (const ArchiveFormatError &e) {
            damaged.push_back(entry.name);
            if (firstFailure.empty()) {
                firstFailure = e.what();
            }
        }
    }
    // What is wrong between the manifest and the entries, if anything (empty:
    // they agree). Asked also when entries are damaged, so that a caller can
    // tell damage in entries only from damage in the manifest too.
    const auto manifestFault = [&]() -> std::string {
        std::string manifestError;
        std::optional<BackupManifest> manifest;
        try {
            // Unchecked, as on a plain open: verifying the tail is about what
            // the update appended, and a manifest whose CRC is wrong but
            // whose text still parses describes an archive that is still
            // whole -- refusing here would roll back an update that finished.
            manifest = BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex), &manifestError);
        } catch (const ArchiveFormatError &e) {
            manifestError = e.what();
        }
        if (!manifest) {
            return ("manifest: " + manifestError);
        }
        // The manifest entry is the one entry no manifest row describes; its
        // timestamp is written equal to the manifest's own createdAt.
        if (reader->entries()[*manifestIndex].mtimeUnix != manifest->createdAtUnix) {
            return ("manifest entry timestamp disagrees with the manifest header");
        }
        // The manifest must describe exactly the archive's entries -- a name
        // that differs on either side is the CD-corruption case ZIP itself
        // cannot detect. Entries that describe the archive rather than the
        // library inside it are the exception, and there are two: the
        // manifest, and the salvage log a damaged-stick backup carries.
        std::size_t metadataEntries = 0;
        for (const CentralEntry &entry : reader->entries()) {
            if (isArchiveMetadataEntry(entry.name)) {
                ++metadataEntries;
            }
        }
        if (manifest->rows.size() + metadataEntries != reader->entries().size()) {
            return ("manifest lists " + std::to_string(manifest->rows.size()) + " rows for "
                        + std::to_string(reader->entries().size() - metadataEntries) + " entries");
        }
        std::unordered_map<std::string, const ManifestRow *> listed;
        listed.reserve(manifest->rows.size());
        for (const ManifestRow &row : manifest->rows) {
            listed.emplace(row.kind == ManifestRow::Kind::Directory ? row.path + "/" : row.path, &row);
        }
        const std::unordered_set<std::string> damagedNames(damaged.begin(), damaged.end());
        for (std::size_t i = 0; i < reader->entries().size(); ++i) {
            const CentralEntry &entry = reader->entries()[i];
            if (i == *manifestIndex || isArchiveMetadataEntry(entry.name)) {
                continue;
            }
            auto it = listed.find(entry.name);
            if (it == listed.end()) {
                return ("entry not in manifest: " + entry.name);
            }
            const ManifestRow &row = *it->second;
            // A damaged file's size and CRC may differ because its central
            // directory record is the damaged part: the row is right then,
            // and the file is already named in `damaged`.
            const bool knownDamaged = !entry.isDirectory && damagedNames.contains(entry.name);
            if ((row.kind == ManifestRow::Kind::Directory) != entry.isDirectory || row.mtimeUnix != entry.mtimeUnix
                || (!knownDamaged && (row.size != entry.size || (!entry.isDirectory && row.crc32 != entry.crc32)))) {
                return ("manifest row disagrees with the entry: " + entry.name);
            }
            listed.erase(it);
        }
        if (!listed.empty()) {
            return ("manifest row without an entry: " + listed.begin()->first);
        }

        return std::string();
    };
    const std::string fault = manifestFault();
    if (manifestAgrees != nullptr) {
        *manifestAgrees = fault.empty();
    }
    if (!damaged.empty()) {
        if (damagedEntries != nullptr) {
            *damagedEntries = damaged;
        }
        return fail(firstFailure);
    }
    if (!fault.empty()) {
        return fail(fault);
    }
    return true;
}

}  // namespace seabass::infrastructure::stick_backup
