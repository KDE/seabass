// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// An incremental backup checks every carried entry's local header against
// the central directory after the commit. Zip64Reader::prefetchLocalHeaders
// reads those headers in a few large reads instead of two small reads per
// entry. What that must not change:
//
//   - the checks: with one header byte damaged (signature, fields, name
//     length, extra length, first and last byte of the name), every entry
//     gives the same offset or the same error as dataOffset alone, whether
//     the damaged header comes first, in the middle or last in its read,
//     or is read on its own;
//   - the reads: headers far apart are read separately, so the entries'
//     data is not read along with them, and a stop request ends the
//     prefetch between reads;
//   - bad sectors: one in the data between two headers, which the walk
//     never reads, changes nothing; one in a header fails as it always
//     did;
//   - the backup: an incremental backup over an archive with a damaged
//     carried header fails with the same status and the same message on
//     the old path and on the new one, and the check after the commit
//     reads the carried headers together on the new path only.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/backup_bench_hooks.hpp"
#include "infrastructure/stick_backup/in_memory_archive_file.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
namespace fs = std::filesystem;

namespace
{

constexpr std::size_t MiB = 1u << 20;
constexpr std::uint64_t HeaderSize = 30;

// An archive in memory that records every read.
class RecordingFile final : public ArchiveFile
{
public:
    explicit RecordingFile(std::vector<std::byte> bytes) : m_bytes(std::move(bytes)) {}

    std::uint64_t size() const override { return m_bytes.size(); }
    void append(std::span<const std::byte> bytes) override { m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end()); }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        if (offset > m_bytes.size() || out.size() > m_bytes.size() - offset) {
            throw ArchiveIoError("read past the end");
        }
        if (onRead) {
            onRead();
        }
        if (badAt && offset <= *badAt && *badAt < offset + out.size()) {
            ++failedReads;
            throw ArchiveIoError("bad sector");
        }
        std::copy_n(m_bytes.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
        reads.emplace_back(offset, out.size());
    }
    void truncate(std::uint64_t newSize) override { m_bytes.resize(newSize); }
    void barrier() override {}

    mutable std::vector<std::pair<std::uint64_t, std::size_t>> reads;
    std::optional<std::uint64_t> badAt;  // a read over this byte fails
    mutable int failedReads = 0;
    std::function<void()> onRead;

private:
    std::vector<std::byte> m_bytes;
};

std::span<const std::byte> asBytes(const std::string &s)
{
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

// Directories, small files with names of many lengths (some deflated),
// and a few large files whose data lies between groups of headers.
std::vector<std::byte> buildArchive()
{
    InMemoryArchiveFile file;
    Zip64Writer writer(file, {});
    const std::int64_t t = 1'700'000'000;
    writer.addDirectory("Contents/", t);
    writer.addDirectory("Contents/Artist/", t + 1);
    for (int i = 0; i < 60; ++i) {
        std::string name = "Contents/Artist/" + std::string(static_cast<std::size_t>(1 + (i * 37) % 180), 'a' + (i % 26))
                           + "-" + std::to_string(i) + ".mp3";
        const std::string content = seabass::testing::incompressible(static_cast<std::size_t>(17 + (i * 911) % 6000),
                                                                     static_cast<std::uint64_t>(i + 1));
        writer.addFileFromMemory(std::move(name), t + i, asBytes(content), nullptr,
                                 i % 3 == 0 ? Compression::Deflate : Compression::Store);
        if (i % 20 == 19) {
            writer.addDirectory("Contents/Album" + std::to_string(i) + "/", t + i);
            const std::string big = seabass::testing::incompressible(2 * MiB, static_cast<std::uint64_t>(100 + i));
            writer.addFileFromMemory("Contents/big" + std::to_string(i) + ".mp3", t + i, asBytes(big));
        }
    }
    // Tiny files, whose headers lie close enough together that only the
    // chunk size ends a read.
    writer.addDirectory("Contents/Tiny/", t + 70);
    for (int i = 0; i < 40; ++i) {
        const std::string content = seabass::testing::incompressible(static_cast<std::size_t>(1 + (i * 7) % 40),
                                                                     static_cast<std::uint64_t>(200 + i));
        writer.addFileFromMemory("Contents/Tiny/t" + std::to_string(i), t + 70 + i, asBytes(content));
    }
    writer.finish("manifest", std::string(ManifestEntryName), t + 100);
    return file.bytes();
}

// dataOffset for every entry, in order, as "@offset" or "!message".
std::vector<std::string> walk(const Zip64Reader &reader)
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        try {
            out.push_back("@" + std::to_string(reader.dataOffset(i)));
        } catch (const ArchiveFormatError &e) {
            out.push_back(std::string("!") + e.what());
        } catch (const ArchiveIoError &e) {
            out.push_back(std::string("!io ") + e.what());
        }
    }
    return out;
}

std::vector<std::size_t> allIndices(const Zip64Reader &reader)
{
    std::vector<std::size_t> all(reader.entries().size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        all[i] = i;
    }
    return all;
}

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

void flipByte(const fs::path &path, std::uint64_t offset)
{
    std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
    io.seekg(static_cast<std::streamoff>(offset));
    char c = 0;
    io.get(c);
    io.seekp(static_cast<std::streamoff>(offset));
    io.put(static_cast<char>(c ^ 0x5a));
}

}  // namespace

int main()
{
    const std::vector<std::byte> pristine = buildArchive();

    // Without damage, the prefetch fills every slot with what dataOffset
    // finds, and the walk after it reads nothing more.
    {
        RecordingFile plain(pristine);
        const std::vector<std::string> expected = walk(Zip64Reader::open(plain));
        RecordingFile file(pristine);
        Zip64Reader reader = Zip64Reader::open(file);
        file.reads.clear();
        reader.prefetchLocalHeaders(allIndices(reader));
        const std::size_t prefetchReads = file.reads.size();
        std::uint64_t bytesRead = 0;
        for (const auto &[offset, length] : file.reads) {
            bytesRead += length;
        }
        assert(walk(reader) == expected);
        assert(file.reads.size() == prefetchReads && "every slot was filled");
        std::cout << "entries " << reader.entries().size() << ", prefetch reads " << prefetchReads << ", bytes "
                  << bytesRead << " of " << pristine.size() << "\n";
        assert(prefetchReads * 10 < reader.entries().size() && "headers are read together");
        assert(bytesRead * 2 < pristine.size() && "the large entries' data is not read with the headers");
        std::cout << "case 1 (the prefetch finds what dataOffset finds, in a few reads) OK\n";
    }

    // One header byte damaged, every entry, every chunk size: the same
    // walk as dataOffset alone, and the damaged entry fails.
    {
        RecordingFile layoutFile(pristine);
        const Zip64Reader layout = Zip64Reader::open(layoutFile);
        const std::size_t count = layout.entries().size();
        std::set<std::string> positions;
        std::set<std::string> messages;
        for (std::size_t k = 0; k < count; ++k) {
            const CentralEntry &entry = layout.entries()[k];
            const std::uint64_t headerAt = entry.localHeaderOffset;
            const std::uint64_t headerEnd = headerAt + HeaderSize + entry.name.size();
            // Signature, version, flags, method, time, date, CRC, both
            // sizes, name length, extra length, the name's two ends.
            for (const std::uint64_t delta : {std::uint64_t{0}, std::uint64_t{4}, std::uint64_t{6}, std::uint64_t{8},
                                              std::uint64_t{10}, std::uint64_t{12}, std::uint64_t{14}, std::uint64_t{18},
                                              std::uint64_t{22}, std::uint64_t{26}, std::uint64_t{28}, HeaderSize,
                                              HeaderSize + entry.name.size() - 1}) {
                std::vector<std::byte> damaged = pristine;
                damaged[headerAt + delta] ^= std::byte{0x5a};
                RecordingFile alone(damaged);
                const std::vector<std::string> expected = walk(Zip64Reader::open(alone));
                assert(expected[k][0] == '!' && "the damaged header fails");
                messages.insert(expected[k].substr(1, expected[k].find(" for ")));
                for (const std::size_t chunk : {std::size_t{1}, std::size_t{200}, std::size_t{1024}, std::size_t{8192},
                                                Zip64Reader::HeaderReadChunkBytes}) {
                    RecordingFile file(damaged);
                    Zip64Reader reader = Zip64Reader::open(file);
                    file.reads.clear();
                    reader.prefetchLocalHeaders(allIndices(reader), chunk);
                    for (const auto &[offset, length] : file.reads) {
                        // A read longer than the chunk holds one header.
                        if (length > chunk && length > HeaderSize + 255) {
                            std::cerr << "a read of " << length << " bytes with chunk " << chunk << "\n";
                            return 1;
                        }
                        if (offset <= headerAt && headerEnd <= offset + length) {
                            const bool first = offset == headerAt;
                            const bool last = headerEnd == offset + length;
                            positions.insert(first && last ? "alone" : first ? "first" : last ? "last" : "middle");
                        }
                    }
                    if (walk(reader) != expected) {
                        std::cerr << "entry " << k << " delta " << delta << " chunk " << chunk << " differs\n";
                        return 1;
                    }
                }
            }
        }
        for (const char *where : {"alone", "first", "middle", "last"}) {
            if (positions.count(where) == 0) {
                std::cerr << "no damaged header was " << where << " in its read\n";
                return 1;
            }
        }
        for (const std::string &m : messages) {
            std::cout << "  seen: " << m << "\n";
        }
        assert(messages.size() >= 4 && "the damage reaches several different checks");
        std::cout << "case 2 (a damaged header gives the same error at the same entry, wherever it sits in a read) OK\n";
    }

    // A stop request ends the prefetch between reads; what it did not
    // read, dataOffset still checks.
    {
        RecordingFile plain(pristine);
        const std::vector<std::string> expected = walk(Zip64Reader::open(plain));
        RecordingFile file(pristine);
        Zip64Reader reader = Zip64Reader::open(file);
        file.reads.clear();
        reader.prefetchLocalHeaders(allIndices(reader), Zip64Reader::HeaderReadChunkBytes, [] { return true; });
        assert(file.reads.empty() && "stopped before the first read");
        int calls = 0;
        reader.prefetchLocalHeaders(allIndices(reader), Zip64Reader::HeaderReadChunkBytes, [&] { return ++calls > 1; });
        assert(file.reads.size() == 1 && "stopped after the first read");
        assert(walk(reader) == expected);
        std::cout << "case 3 (a stop request ends the prefetch between reads) OK\n";
    }

    // The whole backup: an incremental run over an archive whose carried
    // entry has a damaged header fails the same way on both paths.
    {
        const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_carried_header_test";
        fs::remove_all(root);
        const fs::path stick = root / "stick";
        writeFile(stick / "Contents" / "a.mp3", seabass::testing::incompressible(70'000, 1), 1'700'000'000);
        writeFile(stick / "Contents" / "b.mp3", seabass::testing::incompressible(2 * MiB, 2), 1'700'000'001);
        writeFile(stick / "Contents" / "c.mp3", seabass::testing::incompressible(5000, 3), 1'700'000'002);
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", seabass::testing::incompressible(4096, 4),
                  1'700'000'003);
        BackupStickOptions options;
        options.stickRoot = stick;
        options.archivePath = root / "Seabass Backups" / "STICK.zip";
        options.stickIdentifier = "uuid-stick";
        options.stickLabel = "STICK";
        options.freeSpaceMarginBytes = 0;
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);

        const std::string carried = "Contents/c.mp3";
        std::uint64_t headerAt = 0;
        {
            PosixArchiveFile file(options.archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            const Zip64Reader reader = Zip64Reader::open(file);
            headerAt = reader.entries()[*reader.findEntry(carried)].localHeaderOffset;
        }
        writeFile(stick / "Contents" / "a.mp3", seabass::testing::incompressible(70'000, 9), 1'700'000'100);

        std::vector<std::pair<BackupOutcomeStatus, std::string>> outcomes;
        for (const bool old : {true, false}) {
            const fs::path dir = root / (old ? "old" : "new");
            fs::create_directories(dir / "Seabass Backups");
            BackupStickOptions run = options;
            run.archivePath = dir / "Seabass Backups" / "STICK.zip";
            fs::copy_file(options.archivePath, run.archivePath);
            flipByte(run.archivePath, headerAt + 4);  // version needed
            setOldBackupPath(old);
            const BackupStickOutcome outcome = BackupStick::execute(run);
            setOldBackupPath(false);
            std::cout << "  " << (old ? "old" : "new") << ": " << outcome.message << "\n";
            outcomes.emplace_back(outcome.status, outcome.message);
        }
        assert(outcomes[0] == outcomes[1] && "the same status and message on both paths");
        assert(outcomes[1].first == BackupOutcomeStatus::Failed);
        assert(outcomes[1].second.find("archive did not verify after commit: local header fields disagree with the central directory for " + carried)
               != std::string::npos);
        std::cout << "case 4 (a damaged carried header fails the incremental backup the same way on both paths) OK\n";

        // verifyArchiveTail, as the commit calls it for a run that only
        // carried entries: the same answer on both paths, and on the new
        // one the headers read together.
        std::vector<std::size_t> readCounts;
        for (const bool old : {true, false}) {
            const std::string bytes = readFile(options.archivePath);
            const auto view = asBytes(bytes);
            RecordingFile file(std::vector<std::byte>(view.begin(), view.end()));
            setOldBackupPath(old);
            std::string error;
            const bool ok = verifyArchiveTail(file, file.size(), &error);
            setOldBackupPath(false);
            assert(ok && error.empty());
            readCounts.push_back(file.reads.size());
        }
        std::size_t entries = 0;
        {
            PosixArchiveFile file(options.archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            entries = Zip64Reader::open(file).entries().size();
        }
        std::cout << "  verifyArchiveTail reads: old " << readCounts[0] << ", new " << readCounts[1] << ", entries "
                  << entries << "\n";
        assert(readCounts[0] >= readCounts[1] + entries && "the new path reads the headers together");
        fs::remove_all(root);
        std::cout << "case 5 (verifyArchiveTail reads the carried headers together on the new path only) OK\n";
    }

    // Headers exactly the gap limit apart share a read; one byte more
    // and they do not.
    {
        for (const std::size_t over : {std::size_t{0}, std::size_t{1}}) {
            InMemoryArchiveFile built;
            Zip64Writer writer(built, {});
            // Between two headers: the first one's extra field, its data
            // and its data descriptor.
            const std::string content = seabass::testing::incompressible(
                Zip64Reader::HeaderReadMaxGapBytes - 29 - zip::DataDescriptorSize + over, 1);
            writer.addFileFromMemory("a", 1'700'000'000, asBytes(content));
            writer.addFileFromMemory("b", 1'700'000'000, asBytes(content));
            writer.finish("manifest", std::string(ManifestEntryName), 1'700'000'000);
            RecordingFile file(built.bytes());
            const Zip64Reader reader = Zip64Reader::open(file);
            const CentralEntry &a = reader.entries()[0];
            const CentralEntry &b = reader.entries()[1];
            assert(b.localHeaderOffset - (a.localHeaderOffset + HeaderSize + a.name.size())
                   == Zip64Reader::HeaderReadMaxGapBytes + over);
            file.reads.clear();
            reader.prefetchLocalHeaders({0, 1});
            assert(file.reads.size() == 1 + over);
        }
        std::cout << "case 6 (the gap limit decides whether two headers share a read) OK\n";
    }

    // A stick's analysis files: hundreds of 100 - 400 KB entries. Their
    // data must stay unread.
    {
        InMemoryArchiveFile built;
        Zip64Writer writer(built, {});
        const std::string data = seabass::testing::incompressible(400'000, 1);
        for (int i = 0; i < 200; ++i) {
            const std::size_t size = static_cast<std::size_t>(100'000 + (i * 7919) % 300'000);
            writer.addFileFromMemory("PIONEER/USBANLZ/" + std::to_string(i) + ".DAT", 1'700'000'000,
                                     asBytes(data).first(size));
        }
        writer.finish("manifest", std::string(ManifestEntryName), 1'700'000'000);
        RecordingFile file(built.bytes());
        const Zip64Reader reader = Zip64Reader::open(file);
        file.reads.clear();
        reader.prefetchLocalHeaders(allIndices(reader));
        std::uint64_t bytesRead = 0;
        for (const auto &[offset, length] : file.reads) {
            bytesRead += length;
        }
        std::cout << "  " << bytesRead << " bytes read of " << file.size() << "\n";
        assert(bytesRead < reader.entries().size() * (HeaderSize + 255));
        std::cout << "case 7 (mid-sized entries' data is not read with their headers) OK\n";
    }

    // One bad sector. In the data between two headers of a shared read:
    // the walk and the check after a commit come out as if it were not
    // there, and the other groups are still prefetched. In a header: that
    // entry fails with the I/O error, on both paths.
    {
        RecordingFile plain(pristine);
        const Zip64Reader layout = Zip64Reader::open(plain);
        const std::vector<std::string> expected = walk(layout);
        // Entry 10 is a small file in the middle of the first group.
        const std::size_t victim = 10;
        const CentralEntry &entry = layout.entries()[victim];
        assert(!entry.isDirectory && entry.compressedSize > 0);
        {
            RecordingFile file(pristine);
            const Zip64Reader reader = Zip64Reader::open(file);
            file.badAt = layout.dataOffset(victim);
            file.reads.clear();
            reader.prefetchLocalHeaders(allIndices(reader));
            assert(file.failedReads == 1 && "the shared read spans the bad sector");
            assert(!file.reads.empty() && "the groups after it are still read");
            const std::size_t prefetchReads = file.reads.size();
            assert(walk(reader) == expected);
            assert(file.failedReads == 1 && "the walk reads headers only");
            assert(file.reads.size() - prefetchReads < 2 * expected.size() && "the other groups' slots were filled");
        }
        for (const bool old : {true, false}) {
            setOldBackupPath(old);
            RecordingFile file(pristine);
            file.badAt = layout.dataOffset(victim);
            std::string error;
            // This archive's manifest is not a real one: the check gets
            // past every header and fails there.
            assert(!verifyArchiveTail(file, file.size(), &error));
            assert(error.rfind("manifest: ", 0) == 0);
            assert(file.failedReads == (old ? 0 : 1));

            RecordingFile header(pristine);
            header.badAt = entry.localHeaderOffset + 4;
            bool threw = false;
            try {
                verifyArchiveTail(header, header.size(), &error);
            } catch (const ArchiveIoError &) {
                threw = true;
            }
            assert(threw && "a header that cannot be read is still an I/O error");
        }
        setOldBackupPath(false);
        std::cout << "case 8 (a bad sector between headers is not read, one in a header still fails) OK\n";
    }

    // Cancelled while the headers are being read: the check says so, and
    // no further group is read.
    {
        RecordingFile counting(pristine);
        (void)Zip64Reader::open(counting);
        const std::size_t openReads = counting.reads.size();
        CancellationToken cancel;
        RecordingFile file(pristine);
        std::size_t started = 0;
        file.onRead = [&] {
            if (++started == openReads + 1) {
                cancel.cancel();
            }
        };
        std::string error;
        assert(!verifyArchiveTail(file, file.size(), &error, &cancel));
        assert(error == "cancelled");
        assert(file.reads.size() == openReads + 1 && "the first group's read was the last");
        std::cout << "case 9 (a cancel during the header reads ends the check) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
