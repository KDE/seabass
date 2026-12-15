// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The stick backup hashes an entry of 1 MiB or more on a second thread
// (Zip64Writer::EntrySink with BackgroundChecksum). What that must not
// change:
//
//   - the archive: the same stick backs up to the same bytes and the same
//     manifest on the old inline path and on the threaded one, with the
//     updater's 1 MiB chunks and with small ones (where an entry moves to
//     the thread part-way through);
//   - a failure: the hashing thread throwing fails the backup with the
//     reason, a first backup leaves nothing that verifies as a backup and
//     an incremental one leaves the archive byte for byte as it was;
//   - a cancel in the middle of a large entry: no hashing thread is left
//     running, and neither keep nor discard records the half-read entry;
//   - a cancel in a small entry after a large one, or between entries: the
//     idle thread does not wait with its buffers for keep or discard;
//   - a whole file in memory (the pre-save backup's databases, compaction,
//     vacuum): sliced, so the thread never holds a copy of all of it, and
//     the same bytes as the old path;
//   - zlib's 32-bit length: a span of 4 GiB or more gets the right CRC;
//   - compaction, which copies every entry through the same writer: the
//     compacted archive verifies, with the same sums.

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>

#include <zlib.h>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/hashing/background_checksum.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/stick_backup/archive_compactor.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/backup_bench_hooks.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/in_memory_archive_file.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"

#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using seabass::infrastructure::backup::StickBusyError;
using seabass::infrastructure::backup::StickWriteLock;
using seabass::infrastructure::hashing::BackgroundChecksum;
using seabass::infrastructure::hashing::Sha256;
namespace fs = std::filesystem;

namespace
{

constexpr std::size_t MiB = 1u << 20;

void writeFile(const fs::path &path, const std::string &content, std::int64_t mtime)
{
    fs::create_directories(path.parent_path());
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
    }
    fs::last_write_time(path, fromUnixSeconds(mtime));
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return haystack.find(needle) != std::string::npos;
}

bool lockIsFree(const fs::path &archive)
{
    try {
        StickWriteLock probe(journal::lockPathFor(archive));
    } catch (const StickBusyError &) {
        return false;
    }
    return true;
}

// Hashing threads started and not yet joined, of every BackgroundChecksum.
// Counted the same on every platform, and exact at once, where /proc lags
// behind a join.
int hashThreads()
{
    return BackgroundChecksum::liveThreadsForTesting();
}

std::string shaHex(const std::string &bytes)
{
    Sha256 sha;
    sha.update(std::as_bytes(std::span<const char>(bytes.data(), bytes.size())));
    return seabass::infrastructure::hashing::toHex(sha.finish());
}

// Clears the hashing hook and the old-path switch whatever a case does.
struct Restore
{
    ~Restore()
    {
        BackgroundChecksum::setProcessHookForTesting({});
        setOldBackupPath(false);
    }
};

const std::string BigName = "Contents/big.mp3";

struct Fixture
{
    fs::path root;
    fs::path stick;
    fs::path archive;
    BackupStickOptions options;

    Fixture(const fs::path &at, const std::string &archiveName = "STICK.zip")
        : root(at), stick(at / "stick"), archive(at / "Seabass Backups" / archiveName)
    {
        fs::remove_all(root);
        // Below the threshold, exactly on it, one byte over, an odd size
        // past it and several chunks' worth: inline, threaded from the
        // first chunk, and threaded with a short last chunk.
        writeFile(stick / "Contents" / "small.mp3", seabass::testing::incompressible(64 * 1024, 1), 1'700'000'000);
        writeFile(stick / "Contents" / "edge.mp3", seabass::testing::incompressible(MiB, 2), 1'700'000'001);
        writeFile(stick / "Contents" / "edge1.mp3", seabass::testing::incompressible(MiB + 1, 3), 1'700'000'002);
        writeFile(stick / "Contents" / "odd.mp3", seabass::testing::incompressible(3 * MiB + 17, 4), 1'700'000'003);
        writeFile(stick / BigName, seabass::testing::incompressible(9 * MiB, 5), 1'700'000'004);
        writeFile(stick / "Contents" / "empty.mp3", std::string(), 1'700'000'006);
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", seabass::testing::incompressible(4096, 6),
                  1'700'000'005);
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-stick";
        options.stickLabel = "STICK";
        options.freeSpaceMarginBytes = 0;
    }

    BackupManifest manifest() const
    {
        PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        return *BackupManifest::parse(reader.readEntryToString(*reader.findEntry(ManifestEntryName)));
    }

    std::string entryContent(const std::string &name) const
    {
        PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        return reader.readEntryToString(*reader.findEntry(name));
    }

    void changeBigFile()
    {
        writeFile(stick / BigName, seabass::testing::incompressible(9 * MiB, 77), 1'700'000'100);
    }
};

// The manifest with the two clock readings taken out, which are the only
// fields two runs a second apart may differ in.
std::string timelessManifest(BackupManifest manifest)
{
    manifest.createdAtUnix = 0;
    for (GenerationRow &g : manifest.generations) {
        g.createdAtUnix = 0;
    }
    return manifest.serialize();
}

// Old inline path and threaded path, same stick, `chunkSize`: identical
// entries, identical bytes up to the manifest, identical manifest but for
// the clock -- and the whole file identical when both ran in one second.
void expectSameArchive(const fs::path &at, std::size_t chunkSize)
{
    Restore restore;
    Fixture oldRun(at, "OLD.zip");
    oldRun.options.chunkSize = chunkSize;
    BackupStickOptions newOptions = oldRun.options;
    newOptions.archivePath = oldRun.root / "Seabass Backups" / "NEW.zip";

    setOldBackupPath(true);
    assert(BackupStick::execute(oldRun.options).status == BackupOutcomeStatus::Complete);
    setOldBackupPath(false);
    assert(BackupStick::execute(newOptions).status == BackupOutcomeStatus::Complete);

    const std::string oldBytes = readFile(oldRun.archive);
    const std::string newBytes = readFile(newOptions.archivePath);
    PosixArchiveFile oldFile(oldRun.archive, PosixArchiveFile::OpenMode::ReadOnly);
    PosixArchiveFile newFile(newOptions.archivePath, PosixArchiveFile::OpenMode::ReadOnly);
    Zip64Reader oldReader = Zip64Reader::open(oldFile);
    Zip64Reader newReader = Zip64Reader::open(newFile);
    assert(oldReader.entries().size() == newReader.entries().size());
    std::uint64_t manifestOffset = 0;
    std::size_t big = 0;
    for (std::size_t i = 0; i < oldReader.entries().size(); ++i) {
        const CentralEntry &a = oldReader.entries()[i];
        const CentralEntry &b = newReader.entries()[i];
        assert(a.name == b.name && a.localHeaderOffset == b.localHeaderOffset);
        if (a.name == ManifestEntryName) {
            manifestOffset = a.localHeaderOffset;
            continue;
        }
        assert(a.size == b.size && a.compressedSize == b.compressedSize && a.crc32 == b.crc32);
        assert(a.method == b.method && a.mtimeUnix == b.mtimeUnix);
        big += a.size >= MiB ? 1 : 0;
    }
    assert(big == 4 && "the four entries of 1 MiB or more are all in it");
    assert(manifestOffset > 0);
    assert(oldBytes.compare(0, manifestOffset, newBytes, 0, manifestOffset) == 0
           && "every byte before the manifest, data descriptors and their CRCs included, is the same");

    const BackupManifest oldManifest = BackupManifest::parse(oldReader.readEntryToString(*oldReader.findEntry(ManifestEntryName))).value();
    const BackupManifest newManifest = BackupManifest::parse(newReader.readEntryToString(*newReader.findEntry(ManifestEntryName))).value();
    assert(timelessManifest(oldManifest) == timelessManifest(newManifest) && "same rows, same digests");
    const ManifestRow *row = newManifest.findRow(BigName);
    assert(row != nullptr && seabass::infrastructure::hashing::toHex(row->sha256) == shaHex(readFile(oldRun.stick / BigName)));
    if (oldManifest.createdAtUnix == newManifest.createdAtUnix) {
        assert(oldBytes == newBytes && "one second, one archive");
    }
    assert(BackupStick::verify(newOptions.archivePath).ok);
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_threaded_hash_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // BackgroundChecksum continued from sums begun inline gives the sums
    // of the whole stream.
    {
        const std::string data = seabass::testing::incompressible(3 * MiB + 5, 9);
        const auto bytes = std::as_bytes(std::span<const char>(data.data(), data.size()));
        BackgroundChecksum whole;
        whole.feed(bytes);
        const auto expected = whole.finish();

        const std::size_t split = MiB / 3;
        Sha256 sha;
        sha.update(bytes.first(split));
        std::uint32_t crc = 0;
        {
            BackgroundChecksum head(8u << 20, Sha256::Implementation::Automatic, false);
            head.feed(bytes.first(split));
            crc = head.finish().crc32;
        }
        BackgroundChecksum continued(crc, sha, split);
        continued.feed(bytes.subspan(split, MiB));
        continued.feed(bytes.subspan(split + MiB));
        const auto got = continued.finish();
        assert(got.crc32 == expected.crc32 && got.sha256 == expected.sha256 && got.bytes == expected.bytes);

        // The same thread, restarted for the next entry, starts from the
        // new seed and keeps nothing of the stream before.
        continued.restart(crc, sha, split);
        continued.feed(bytes.subspan(split));
        const auto again = continued.finish();
        assert(again.crc32 == expected.crc32 && again.sha256 == expected.sha256 && again.bytes == expected.bytes);
        continued.restart(0, Sha256(), 0);
        continued.feed(bytes);
        const auto fresh = continued.finish();
        assert(fresh.crc32 == expected.crc32 && fresh.sha256 == expected.sha256 && fresh.bytes == expected.bytes);
        std::cout << "case 1 (sums continued on the thread equal the sums of the whole stream, also after "
                     "restart) OK\n";
    }

    // A failure on the hashing thread reaches the caller: from feed() once
    // the thread has stopped, and from finish() in any case.
    {
        Restore restore;
        const std::thread::id caller = std::this_thread::get_id();
        std::atomic<bool> thrownOnThread{false};
        BackgroundChecksum::setProcessHookForTesting([&](std::uint64_t soFar) {
            if (soFar >= MiB) {
                thrownOnThread = std::this_thread::get_id() != caller;
                throw std::runtime_error("hash thread failed");
            }
        });
        const std::string data = seabass::testing::incompressible(MiB, 10);
        const auto chunk = std::as_bytes(std::span<const char>(data.data(), data.size()));
        {
            BackgroundChecksum sums;
            sums.feed(chunk);
            sums.feed(chunk);
            bool caught = false;
            try {
                sums.finish();
            } catch (const std::runtime_error &e) {
                caught = std::string(e.what()) == "hash thread failed";
            }
            assert(caught && thrownOnThread);
        }
        {
            BackgroundChecksum sums(8u << 20);
            bool caught = false;
            try {
                // The thread stops at the second chunk; a feed after that
                // finds it stopped (queue empty, room) and says why.
                for (int i = 0; i < 64; ++i) {
                    sums.feed(chunk);
                }
            } catch (const std::runtime_error &e) {
                caught = std::string(e.what()) == "hash thread failed";
            }
            assert(caught && "feed() rethrows once the thread has failed");
        }
        std::cout << "case 2 (a failure on the hashing thread is rethrown by feed and finish) OK\n";
    }

    // The same stick, old inline path against the threaded one.
    expectSameArchive(root / "same-1mib", 1u << 20);
    std::cout << "case 3 (old and threaded path write the same archive and manifest, 1 MiB chunks) OK\n";
    expectSameArchive(root / "same-small", 256u << 10);
    std::cout << "case 4 (the same with 256 KiB chunks, the thread taking over part-way) OK\n";

    // The hashing thread fails in a first backup: refused with the reason,
    // the lock free, nothing that verifies; the next run completes.
    {
        Restore restore;
        Fixture f(root / "first-fails");
        const std::thread::id caller = std::this_thread::get_id();
        std::atomic<bool> thrownOnThread{false};
        BackgroundChecksum::setProcessHookForTesting([&](std::uint64_t soFar) {
            if (soFar >= 2 * MiB) {
                thrownOnThread = std::this_thread::get_id() != caller;
                throw std::runtime_error("hash thread failed");
            }
        });
        const BackupStickOutcome failed = BackupStick::execute(f.options);
        BackgroundChecksum::setProcessHookForTesting({});
        std::cout << "  the backup failed as arranged: " << failed.message << '\n';
        assert(thrownOnThread && "the failure came from the hashing thread");
        assert(failed.status == BackupOutcomeStatus::Failed);
        assert(contains(failed.message, "The backup could not be written, so no backup was made: hash thread failed"));
        assert(lockIsFree(f.archive));
        assert(!BackupStick::verify(f.archive).ok && "no backup was made");
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        assert(BackupStick::verify(f.archive).ok);
        std::cout << "case 5 (a hashing-thread failure fails a first backup cleanly; the next run completes) OK\n";
    }

    // The same in an incremental backup: the archive is byte for byte the
    // one before, and still verifies with the old content.
    {
        Restore restore;
        Fixture f(root / "incremental-fails");
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        const std::string before = readFile(f.archive);
        const std::string oldBig = readFile(f.stick / BigName);
        f.changeBigFile();
        BackgroundChecksum::setProcessHookForTesting([&](std::uint64_t soFar) {
            if (soFar >= 2 * MiB) {
                throw std::runtime_error("hash thread failed");
            }
        });
        const BackupStickOutcome failed = BackupStick::execute(f.options);
        BackgroundChecksum::setProcessHookForTesting({});
        assert(failed.status == BackupOutcomeStatus::Failed);
        assert(contains(failed.message, "The backup could not be written, so it was not changed: hash thread failed"));
        assert(lockIsFree(f.archive));
        assert(readFile(f.archive) == before && "no torn archive: the old one, as it was");
        assert(BackupStick::verify(f.archive).ok);
        assert(f.entryContent(BigName) == oldBig);
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        assert(f.entryContent(BigName) == readFile(f.stick / BigName));
        std::cout << "case 6 (a hashing-thread failure in an incremental backup leaves the archive as it was) OK\n";
    }

    // Cancel two chunks into a large entry, with its hashing thread
    // running: no thread outlives the run, and neither decision records
    // the half-read entry.
    for (const bool keep : {false, true}) {
        Restore restore;
        Fixture f(root / (keep ? "cancel-keep" : "cancel-discard"));
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        const std::string before = readFile(f.archive);
        const std::string oldBig = readFile(f.stick / BigName);
        f.changeBigFile();

        int threadsWhileHashing = -1;
        std::uint64_t bigStart = 0;
        bool inBig = false;
        f.options.onProgress = [&](const BackupProgress &p) {
            if (p.phase != BackupProgress::Phase::Reading || p.currentFile != BigName) {
                return;
            }
            if (!inBig) {
                inBig = true;
                bigStart = p.bytesDone;
            }
            if (p.bytesDone - bigStart >= 2 * MiB && !f.options.cancel.cancelled()) {
                threadsWhileHashing = hashThreads();
                f.options.cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(f.options);
        assert(outcome.status == BackupOutcomeStatus::Cancelled && outcome.pending);
        assert(threadsWhileHashing == 1 && "the large entry was being hashed on its own thread");
        assert(hashThreads() == 0 && "no hashing thread outlives the cancel");
        if (keep) {
            // The large file is the only change, so nothing new was finished:
            // keep has nothing to keep and leaves the archive as it was. If
            // the run order ever finishes another entry first, keep commits
            // it, and the large entry must still be the old one.
            const BackupOutcomeStatus kept = outcome.pending->keep().status;
            assert(kept == BackupOutcomeStatus::Discarded || kept == BackupOutcomeStatus::KeptPartial);
            if (kept == BackupOutcomeStatus::Discarded) {
                assert(readFile(f.archive) == before);
            }
            assert(BackupStick::verify(f.archive).ok);
            const BackupManifest manifest = f.manifest();
            const ManifestRow *row = manifest.findRow(BigName);
            assert(row != nullptr && seabass::infrastructure::hashing::toHex(row->sha256) == shaHex(oldBig) && "the half-read entry was not recorded");
            assert(f.entryContent(BigName) == oldBig);
        } else {
            outcome.pending->discard();
            assert(readFile(f.archive) == before && "discard leaves the archive as it was");
        }
        assert(lockIsFree(f.archive));
        std::cout << "case " << (keep ? 8 : 7) << " (cancel inside a large entry, then "
                  << (keep ? "keep" : "discard") << ": no thread left, no half entry recorded) OK\n";
    }

    // Cancel after a large entry has finished, so the writer's thread sits
    // idle: inside the small entry that follows (the sink is abandoned), and
    // between two entries (the backup stops before the next one). Either
    // way the thread is gone while the run waits for keep or discard, and
    // keep still commits the large entry with the right sums.
    for (const bool insideSmall : {true, false}) {
        Restore restore;
        Fixture f(root / (insideSmall ? "cancel-small" : "cancel-between"));
        const std::string smallName = "Contents/small.mp3";
        std::string finishedLarge;
        int threadsAtCancel = -1;
        std::size_t filesDone = 0;
        f.options.onProgress = [&](const BackupProgress &p) {
            if (p.phase != BackupProgress::Phase::Reading || f.options.cancel.cancelled()) {
                return;
            }
            const bool fileFinished = p.filesDone != filesDone;
            filesDone = p.filesDone;
            if (fileFinished && p.currentFile == BigName) {
                finishedLarge = p.currentFile;
                if (!insideSmall) {
                    threadsAtCancel = hashThreads();
                    f.options.cancel.cancel();
                }
            } else if (insideSmall && !fileFinished && p.currentFile == smallName && !finishedLarge.empty()) {
                threadsAtCancel = hashThreads();
                f.options.cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(f.options);
        assert(outcome.status == BackupOutcomeStatus::Cancelled && outcome.pending);
        assert(finishedLarge == BigName && "the large entry finished before the cancel");
        assert(threadsAtCancel == 1 && "the thread of the finished large entry was still there, idle");
        assert(hashThreads() == 0 && "no thread waits for keep or discard");
        assert(outcome.pending->keep().status == BackupOutcomeStatus::KeptPartial);
        assert(hashThreads() == 0);
        assert(BackupStick::verify(f.archive).ok);
        const BackupManifest kept = f.manifest();
        const ManifestRow *row = kept.findRow(BigName);
        assert(row != nullptr && "the finished large entry was kept");
        assert(seabass::infrastructure::hashing::toHex(row->sha256) == shaHex(readFile(f.stick / BigName)));
        assert(f.manifest().findRow(smallName) == nullptr && "the cancelled small entry was not recorded");
        assert(lockIsFree(f.archive));
        std::cout << "case " << (insideSmall ? 9 : 10) << " (cancel "
                  << (insideSmall ? "inside a small entry" : "between entries")
                  << " after a large one: the idle thread is gone before keep) OK\n";
    }

    // A whole file in memory, as the pre-save backup passes a database and
    // compaction and vacuum pass what they copy: the thread is fed slices,
    // never one buffer of the whole file, and the archive is byte for byte
    // what the old inline path writes, stored and deflated.
    {
        Restore restore;
        std::string content = seabass::testing::incompressible(12 * MiB + 333, 21);
        for (std::size_t i = 0; i < 12 * MiB; ++i) {
            content.push_back(static_cast<char>("compressible "[i % 13]));
        }
        const auto bytes = std::as_bytes(std::span<const char>(content.data(), content.size()));
        Sha256 sha;
        sha.update(bytes);
        const auto expectedSha = sha.finish();
        const std::uint32_t expectedCrc = seabass::infrastructure::hashing::crc32Update(0, bytes);

        auto writeArchive = [&](bool old) {
            setOldBackupPath(old);
            InMemoryArchiveFile file;
            Zip64Writer writer(file, {});
            for (const Compression compression : {Compression::Store, Compression::Deflate}) {
                seabass::infrastructure::hashing::Sha256Digest digest{};
                const std::string name = compression == Compression::Store ? "m.db" : "m.db.deflated";
                const CentralEntry entry = writer.addFileFromMemory(name, 1'700'000'000, bytes, &digest, compression);
                assert(entry.crc32 == expectedCrc && digest == expectedSha && entry.size == content.size());
            }
            writer.finish("{}", "manifest.json", 1'700'000'000);
            setOldBackupPath(false);
            return file.bytes();
        };
        const auto oldBytes = writeArchive(true);
        BackgroundChecksum::resetLargestBufferForTesting();
        const auto newBytes = writeArchive(false);
        const std::size_t largest = BackgroundChecksum::largestBufferForTesting();
        std::cout << "  largest buffer queued for the hashing thread: " << largest << " bytes\n";
        assert(largest > 0 && "the entry was hashed on the thread");
        assert(largest <= Zip64Writer::WriteSliceBytes && "never a buffer of the whole file");
        assert(oldBytes == newBytes && "the same archive as the old path");
        std::cout << "case 11 (a 24 MiB in-memory entry goes to the thread in slices of 1 MiB, same bytes as "
                     "before) OK\n";
    }

#if !defined(_WIN32)
    // zlib's crc32 takes a 32-bit length: hashed in one call, a span of
    // 4 GiB and more would be cut to its remainder. 4 GiB + 4097 zero bytes
    // of untouched anonymous memory, which all read the kernel's one zero
    // page, so nothing near 4 GiB is allocated; hashed inline, so nothing
    // is copied. The CRC it must give comes from zlib's crc32_combine.
    // Not on Windows, which has no mmap; there the case is left out when
    // compiling rather than skipped at run time. Elsewhere a failed mmap
    // fails the test: a skip would pass without checking anything.
    {
        static_assert(sizeof(std::size_t) >= 8, "a span past 4 GiB needs a 64-bit size_t");
        const std::uint64_t size = (std::uint64_t{4} << 30) + 4097;
        void *mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mapped == MAP_FAILED) {
            std::cerr << "case 12: no 4 GiB of address space for the mapping\n";
            return 1;
        }
        const std::vector<Bytef> zeros(16 * MiB, 0);
        const uLong crcBlock = ::crc32(0L, zeros.data(), static_cast<uInt>(zeros.size()));
        uLong expected = ::crc32(0L, Z_NULL, 0);
        for (std::size_t done = 0; done + zeros.size() <= size; done += zeros.size()) {
            expected = ::crc32_combine(expected, crcBlock, static_cast<z_off_t>(zeros.size()));
        }
        expected = ::crc32(expected, zeros.data(), static_cast<uInt>(size % zeros.size()));

        BackgroundChecksum inline_(8u << 20, Sha256::Implementation::Automatic, false);
        inline_.feed(std::span<const std::byte>(static_cast<const std::byte *>(mapped), size));
        const auto got = inline_.finish();
        munmap(mapped, size);
        assert(got.bytes == size);
        assert(got.crc32 == static_cast<std::uint32_t>(expected) && "the CRC covers all 4 GiB + 4097 bytes");
        std::cout << "case 12 (a span past 4 GiB gets the CRC of all of it) OK\n";
    }
#endif

    // Compaction copies every live entry through Zip64Writer, so its large
    // ones are hashed on the thread too: the compacted archive verifies,
    // and every entry has the CRC it had and the manifest's SHA-256.
    {
        Restore restore;
        Fixture f(root / "compact");
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        const fs::path compacted = f.archive.parent_path() / "COMPACTED.zip";
        {
            PosixArchiveFile sourceFile(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(sourceFile);
            const BackupManifest manifest = f.manifest();
            PosixArchiveFile destination(compacted, PosixArchiveFile::OpenMode::ReadWrite);
            const int threadsBefore = hashThreads();
            BackgroundChecksum::resetLargestBufferForTesting();
            const CompactionResult result = compactArchive(reader, manifest, destination);
            assert(!result.cancelled && result.entries > 0);
            assert(BackgroundChecksum::largestBufferForTesting() > 0 && "compaction hashed on the thread");
            assert(hashThreads() == threadsBefore && "compaction's writer is gone, and its thread with it");
        }
        assert(BackupStick::verify(compacted).ok);
        PosixArchiveFile before(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
        PosixArchiveFile after(compacted, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader beforeReader = Zip64Reader::open(before);
        Zip64Reader afterReader = Zip64Reader::open(after);
        std::size_t large = 0;
        for (const CentralEntry &entry : beforeReader.entries()) {
            const auto other = afterReader.findEntry(entry.name);
            assert(other && "every entry is in the compacted archive");
            const CentralEntry &copied = afterReader.entries()[*other];
            assert(copied.size == entry.size && copied.crc32 == entry.crc32);
            large += entry.size >= MiB ? 1 : 0;
        }
        assert(large == 4);
        const BackupManifest manifest = BackupManifest::parse(afterReader.readEntryToString(*afterReader.findEntry(ManifestEntryName))).value();
        const ManifestRow *row = manifest.findRow(BigName);
        assert(row != nullptr && seabass::infrastructure::hashing::toHex(row->sha256) == shaHex(afterReader.readEntryToString(*afterReader.findEntry(BigName))));
        std::cout << "case 13 (a compaction round trip with large entries verifies, with the same sums) OK\n";
    }

    // At the writer: a small entry abandoned after a large one joins the
    // idle thread at once, not only when the backup's pending step does;
    // and the old-path switch is read once per entry, so flipping it in the
    // middle of an entry hashed on the thread changes nothing.
    {
        Restore restore;
        const std::string big = seabass::testing::incompressible(2 * MiB + 77, 31);
        const auto bigBytes = std::as_bytes(std::span<const char>(big.data(), big.size()));
        const std::string small(1024, 's');
        const auto smallBytes = std::as_bytes(std::span<const char>(small.data(), small.size()));
        {
            InMemoryArchiveFile file;
            Zip64Writer writer(file, {});
            const int threadsBefore = hashThreads();
            writer.addFileFromMemory("big", 1'700'000'000, bigBytes, nullptr, Compression::Store);
            assert(hashThreads() == threadsBefore + 1 && "the thread waits idle for the next large entry");
            {
                auto sink = writer.beginFile("small", 1'700'000'000);
                sink.write(smallBytes);
            }
            assert(hashThreads() == threadsBefore && "the abandoned entry joined the idle thread");
            writer.finish("{}", "manifest.json", 1'700'000'000);
        }
        {
            InMemoryArchiveFile file;
            Zip64Writer writer(file, {});
            auto sink = writer.beginFile("switched", 1'700'000'000);
            sink.write(bigBytes);
            setOldBackupPath(true);
            sink.write(smallBytes);
            setOldBackupPath(false);
            sink.write(bigBytes);
            const CentralEntry entry = sink.finish();
            std::string all = big + small + big;
            const auto allBytes = std::as_bytes(std::span<const char>(all.data(), all.size()));
            assert(entry.size == all.size());
            assert(entry.crc32 == seabass::infrastructure::hashing::crc32Update(0, allBytes) &&
                   "the CRC covers every byte, the ones written while the switch was on too");
            assert(seabass::infrastructure::hashing::toHex(sink.sha256()) == shaHex(all));
            writer.finish("{}", "manifest.json", 1'700'000'000);
        }
        std::cout << "case 14 (an abandoned small entry joins the idle thread; the old-path switch holds per "
                     "entry) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all cases passed\n";
    return 0;
}
