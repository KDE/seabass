// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Browsing a stick backup in place: the cues a library reports must be
// identical whether its analysis files come off a real PIONEER folder or
// out of the ZIP, with nothing extracted.
//
// Runs against the committed anonymized library fixture, so this is real
// rekordbox data (real ANLZ .EXT sections, real cue colors), not
// synthesised bytes -- the point is that the parse is unchanged, and only
// a synthetic archive of the real thing can show that.
//
// Both compression methods are covered: a backup of a stick may store or
// deflate an entry, and the reader inflates raw deflate streams itself.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/stick_backup/archive_anlz_source.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::stick_backup;
using seabass::infrastructure::rekordbox::AnlzByteSource;
using seabass::infrastructure::rekordbox::anlzRelativePath;
using seabass::infrastructure::stick_backup::ArchiveAnlzSource;
using seabass::infrastructure::rekordbox::FilesystemAnlzSource;
using seabass::infrastructure::rekordbox::KaitaiRekordboxReader;

namespace
{

std::string readWholeFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// A stick backup of `pioneerRoot`, entries named the way a real backup of
// a stick root names them ("PIONEER/...").
void writeArchiveOf(const fs::path &archivePath, const fs::path &pioneerRoot, Compression compression)
{
    PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    for (const auto &entry : fs::recursive_directory_iterator(pioneerRoot)) {
        const std::string name = "PIONEER/" + seabass::pathToGenericUtf8(fs::relative(entry.path(), pioneerRoot));
        if (entry.is_directory()) {
            writer.addDirectory(name + "/", 1);
            continue;
        }
        const std::string content = readWholeFile(entry.path());
        Zip64Writer::EntrySink sink = writer.beginFile(name, 1, compression);
        sink.write(zip::bytesOf(std::string_view(content)));
        sink.finish();
    }
    writer.finish("{}", "MANIFEST.json", 1);
}

struct CueDigest
{
    std::string trackSourceId;
    std::size_t cueCount = 0;
    std::string detail;  // every cue, so a difference names itself
};

std::vector<CueDigest> digestOf(KaitaiRekordboxReader &reader)
{
    std::vector<CueDigest> out;
    for (const auto &track : reader.readAll()) {
        CueDigest d;
        d.trackSourceId = track.sourceId;
        d.cueCount = track.cues.size();
        for (const auto &cue : track.cues) {
            d.detail += (cue.kind == seabass::domain::CuePoint::Kind::Hot ? "hot" : "mem");
            d.detail += ":" + std::to_string(cue.hotCueNumber) + "@" + std::to_string(cue.positionMs) + ":"
                        + cue.color + (cue.isLoop ? ":loop" : "") + ";";
        }
        out.push_back(std::move(d));
    }
    return out;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: archive_anlz_source_test <anonymized_library dir>\n";
        return 2;
    }
    const fs::path fixture = fs::path(argv[1]) / "rekordbox";
    if (!fs::exists(fixture / "rekordbox" / "export.pdb")) {
        std::cerr << "fixture missing: " << fixture << "\n";
        return 1;
    }

    const fs::path scratch = seabass::testing::scratchRoot() / "archive-anlz-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);

    // Baseline: the library as read off a real folder.
    KaitaiRekordboxReader onDisk(seabass::pathToUtf8(fixture));
    const std::vector<CueDigest> expected = digestOf(onDisk);
    assert(!expected.empty());
    std::size_t totalCues = 0;
    for (const auto &d : expected) {
        totalCues += d.cueCount;
    }
    assert(totalCues > 0 && "fixture has no cues, so this test would prove nothing");
    std::cout << "baseline: " << expected.size() << " tracks, " << totalCues << " cues from the folder\n";

    for (const auto compression : {Compression::Store, Compression::Deflate}) {
        const bool deflated = compression == Compression::Deflate;
        const fs::path archivePath = scratch / (deflated ? "deflate.zip" : "store.zip");
        writeArchiveOf(archivePath, fixture, compression);

        // export.pdb still comes from a real file (the pdb parser seeks
        // all over it); only the analysis files come from the archive.
        auto archiveFile = std::make_shared<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
        auto reader = std::make_shared<const Zip64Reader>(Zip64Reader::open(*archiveFile));
        auto source = std::make_shared<ArchiveAnlzSource>(reader, "PIONEER/");

        KaitaiRekordboxReader fromArchive(seabass::pathToUtf8(fixture), source);
        const std::vector<CueDigest> actual = digestOf(fromArchive);

        assert(actual.size() == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            assert(actual[i].trackSourceId == expected[i].trackSourceId);
            if (actual[i].detail != expected[i].detail) {
                std::cerr << "cue mismatch on track " << expected[i].trackSourceId << "\n  folder:  "
                          << expected[i].detail << "\n  archive: " << actual[i].detail << "\n";
                return 1;
            }
        }
        std::cout << "case " << (deflated ? "2 (deflated" : "1 (stored") << " archive) OK: " << totalCues
                  << " cues identical, nothing extracted\n";

        // Nothing was written next to the archive: the whole point is
        // that ANLZ never lands on disk.
        std::size_t filesInScratch = 0;
        for (const auto &entry : fs::directory_iterator(scratch)) {
            filesInScratch += entry.is_regular_file() ? 1 : 0;
        }
        assert(filesInScratch <= 2);  // the two archives themselves, nothing more
    }

    // A track whose analysis file is not in the backup reads as "no
    // cues", exactly as a missing file off a real stick does -- and a
    // missing file is not damage.
    {
        const fs::path archivePath = scratch / "store.zip";
        auto archiveFile = std::make_shared<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
        auto reader = std::make_shared<const Zip64Reader>(Zip64Reader::open(*archiveFile));
        ArchiveAnlzSource source(reader, "PIONEER/");
        bool damaged = false;
        assert(!source.read("USBANLZ/NOPE/00000000/ANLZ0000.EXT", &damaged).has_value());
        assert(!damaged && "a missing entry is not damage");
        std::cout << "case 3 (analysis file absent from the backup) OK\n";
    }

    // The relative path is what both a folder and an archive entry are
    // built from, so its two forms have to be right.
    {
        const std::string stored = "/PIONEER/USBANLZ/P05D/000117F3/ANLZ0000.DAT";
        assert(anlzRelativePath(stored, /*wantExt=*/true) == "USBANLZ/P05D/000117F3/ANLZ0000.EXT");
        assert(anlzRelativePath(stored, /*wantExt=*/false) == "USBANLZ/P05D/000117F3/ANLZ0000.DAT");
        // Already relative, or oddly rooted: left alone rather than mangled.
        assert(anlzRelativePath("USBANLZ/X/Y/ANLZ0000.DAT", false) == "USBANLZ/X/Y/ANLZ0000.DAT");
        std::cout << "case 4 (relative path forms) OK\n";
    }

    // An analysis entry that is there but will not inflate (one changed
    // byte in its deflated data) is damage, not a missing file: read()
    // says so through its flag, and the cue reader reports the track's
    // cues as damaged -- the hot cues 1-3 live only in the .DAT's legacy
    // list, so an unreadable .DAT must not vanish as "never analysed".
    {
        // The .DAT of a track the library really references (the archive
        // holds every file under rekordbox/, not only the referenced ones).
        std::string analyzePath;
        {
            KaitaiRekordboxReader probe(seabass::pathToUtf8(fixture));
            for (const auto &t : probe.readAll()) {
                if (!t.analysisFile.empty()) {
                    analyzePath = t.analysisFile;
                    break;
                }
            }
        }
        assert(!analyzePath.empty());
        const std::string rel = anlzRelativePath(analyzePath, /*wantExt=*/false);
        const std::string datEntry = "PIONEER/" + rel;

        const fs::path archivePath = scratch / "deflate.zip";
        std::size_t datIndex = 0;
        bool datFound = false;
        {
            PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                if (reader.entries()[i].name == datEntry) {
                    datIndex = i;
                    datFound = true;
                    break;
                }
            }
            assert(datFound && "the track's .DAT is in the archive");
            std::string bytes = readWholeFile(archivePath);
            // The first byte of a deflate stream holds its block type:
            // flipped, inflate fails at once instead of decoding to
            // something else.
            const std::size_t at = static_cast<std::size_t>(reader.dataOffset(datIndex));
            bytes[at] = static_cast<char>(static_cast<unsigned char>(bytes[at]) ^ 0xFF);
            std::ofstream out(archivePath, std::ios::binary | std::ios::trunc);
            out << bytes;
        }

        auto archiveFile = std::make_shared<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
        auto reader = std::make_shared<const Zip64Reader>(Zip64Reader::open(*archiveFile));
        auto source = std::make_shared<ArchiveAnlzSource>(reader, "PIONEER/");
        bool damaged = false;
        assert(!source->read(rel, &damaged).has_value());
        assert(damaged && "an entry that is there but will not inflate is damage, not missing");

        bool cuesDamaged = false;
        const auto cues = seabass::infrastructure::rekordbox::readAnalysisFileCues(*source, analyzePath, nullptr,
                                                                                    &cuesDamaged);
        (void)cues;
        assert(cuesDamaged && "the unreadable .DAT reports the track's cues as damaged");

        KaitaiRekordboxReader fromArchive(seabass::pathToUtf8(fixture), source);
        bool found = false;
        for (const auto &track : fromArchive.readAll()) {
            if (anlzRelativePath(track.analysisFile, /*wantExt=*/false) == rel) {
                found = true;
                assert(track.cuesDamaged);
                assert(!track.cueFileMissing && "damage is not reported as a missing analysis file");
            }
        }
        assert(found);
        std::cout << "case 5 (an unreadable .DAT entry is damage, not a missing file) OK\n";
    }

    // The .EXT damaged instead of the .DAT: readAnalysisFileCues stops at
    // the .EXT (it is read first), so the cue reader's nullopt branch runs
    // with cuesDamaged set -- the track's cues are damaged, not missing.
    {
        std::string analyzePath;
        {
            KaitaiRekordboxReader probe(seabass::pathToUtf8(fixture));
            for (const auto &t : probe.readAll()) {
                if (!t.analysisFile.empty()) {
                    analyzePath = t.analysisFile;
                    break;
                }
            }
        }
        assert(!analyzePath.empty());
        const std::string relExt = anlzRelativePath(analyzePath, /*wantExt=*/true);
        const std::string extEntry = "PIONEER/" + relExt;

        const fs::path archivePath = scratch / "deflate-ext.zip";
        writeArchiveOf(archivePath, fixture, Compression::Deflate);
        std::size_t extIndex = 0;
        bool extFound = false;
        {
            PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                if (reader.entries()[i].name == extEntry) {
                    extIndex = i;
                    extFound = true;
                    break;
                }
            }
            assert(extFound && "the track's .EXT is in the archive");
            std::string bytes = readWholeFile(archivePath);
            const std::size_t at = static_cast<std::size_t>(reader.dataOffset(extIndex));
            bytes[at] = static_cast<char>(static_cast<unsigned char>(bytes[at]) ^ 0xFF);
            std::ofstream out(archivePath, std::ios::binary | std::ios::trunc);
            out << bytes;
        }

        auto archiveFile = std::make_shared<PosixArchiveFile>(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
        auto reader = std::make_shared<const Zip64Reader>(Zip64Reader::open(*archiveFile));
        auto source = std::make_shared<ArchiveAnlzSource>(reader, "PIONEER/");
        bool damaged = false;
        assert(!source->read(relExt, &damaged).has_value());
        assert(damaged && "an entry that is there but will not inflate is damage, not missing");

        bool cuesDamaged = false;
        const auto cues = seabass::infrastructure::rekordbox::readAnalysisFileCues(*source, analyzePath, nullptr,
                                                                                    &cuesDamaged);
        assert(!cues.has_value() && "the damaged .EXT yields no cues");
        assert(cuesDamaged && "the unreadable .EXT reports the track's cues as damaged");

        KaitaiRekordboxReader fromArchive(seabass::pathToUtf8(fixture), source);
        bool found = false;
        for (const auto &track : fromArchive.readAll()) {
            if (anlzRelativePath(track.analysisFile, /*wantExt=*/false) == anlzRelativePath(analyzePath, /*wantExt=*/false)) {
                found = true;
                assert(track.cuesDamaged);
                assert(!track.cueFileMissing && "damage is not reported as a missing analysis file");
                assert(track.cues.empty());
            }
        }
        assert(found);
        std::cout << "case 6 (an unreadable .EXT entry is damage, not a missing file) OK\n";
    }

    // The same damaged .EXT through the OneLibrary reader, whose
    // readAnalysis owns the `!cues && !track.cuesDamaged` branch: a file
    // that is there but unreadable must not be reported as a missing
    // analysis file, or no player would be told the track has cues it
    // may be missing.
    {
        // Pick the analysis file from the OneLibrary catalog itself.
        std::string analyzePath;
        {
            seabass::infrastructure::onelibrary::OneLibraryReader probe(seabass::pathToUtf8(fixture));
            for (const auto &t : probe.readTracks()) {
                if (!t.analysisFile.empty()) {
                    analyzePath = t.analysisFile;
                    break;
                }
            }
        }
        assert(!analyzePath.empty() && "the OneLibrary catalog names an analysis file");
        const std::string relExt = anlzRelativePath(analyzePath, /*wantExt=*/true);
        const std::string extEntry = "PIONEER/" + relExt;

        const fs::path archivePath = scratch / "deflate-ext-onelibrary.zip";
        writeArchiveOf(archivePath, fixture, Compression::Deflate);
        {
            PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            std::size_t extIndex = reader.entries().size();
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                if (reader.entries()[i].name == extEntry) {
                    extIndex = i;
                    break;
                }
            }
            assert(extIndex != reader.entries().size() && "the track's .EXT is in the archive");
            std::string bytes = readWholeFile(archivePath);
            const std::size_t at = static_cast<std::size_t>(reader.dataOffset(extIndex));
            bytes[at] = static_cast<char>(static_cast<unsigned char>(bytes[at]) ^ 0xFF);
            std::ofstream out(archivePath, std::ios::binary | std::ios::trunc);
            out << bytes;
        }

        // A browsed backup: an extracted catalog folder whose marker
        // names the archive, so the reader serves analysis files out of
        // the ZIP, nothing extracted.
        const fs::path browsedRoot = scratch / "browsed-ext";
        const fs::path browsedPioneer = browsedRoot / "PIONEER";
        fs::create_directories(browsedPioneer / "rekordbox");
        for (const std::string name : {"exportLibrary.db", "exportLibrary.db-wal", "exportLibrary.db-shm"}) {
            const fs::path from = fixture / "rekordbox" / name;
            if (fs::exists(from)) {
                fs::copy_file(from, browsedPioneer / "rekordbox" / name, fs::copy_options::overwrite_existing);
            }
        }
        {
            std::ofstream marker(browsedRoot / seabass::infrastructure::local::BrowsedBackupMarkerName);
            marker << seabass::pathToUtf8(archivePath) << "\n"
                   << seabass::pathToUtf8(fs::weakly_canonical(browsedRoot)) << "\n";
        }

        seabass::infrastructure::onelibrary::OneLibraryReader fromArchive(seabass::pathToUtf8(browsedPioneer));
        bool found = false;
        for (const auto &track : fromArchive.readAll()) {
            if (anlzRelativePath(track.analysisFile, /*wantExt=*/false) == anlzRelativePath(analyzePath, /*wantExt=*/false)) {
                found = true;
                assert(track.cuesDamaged && "the unreadable .EXT reports the track's cues as damaged");
                assert(!track.cueFileMissing && "damage is not reported as a missing analysis file");
                assert(track.cues.empty());
            }
        }
        assert(found && "the damaged .EXT's track is in the OneLibrary catalog");
        std::cout << "case 7 (a damaged .EXT through the OneLibrary reader is damage, not a missing file) OK\n";
    }

    fs::remove_all(scratch);
    std::cout << "archive_anlz_source_test: all cases passed\n";
    return 0;
}
