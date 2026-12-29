// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <zlib.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include <djinterop/djinterop.hpp>

#include "application/use_cases/anonymize_library.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/little_endian.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "folder_link.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::rekordbox;
namespace fs = std::filesystem;
using Pdb = rekordbox_pdb_t;

namespace
{

constexpr uint32_t LenPage = 512;

// The smallest possible structurally-real export.pdb with one real
// title string -- this test only exercises AnonymizeLibrary's own
// orchestration (calling both catalog anonymizers, writing the
// manifest, computing sizes), not the anonymization mechanics
// themselves, which rekordbox_library_anonymizer_test.cpp and
// pdb_row_writer_string_test.cpp already cover thoroughly.
std::string buildMinimalRekordboxPdb()
{
    std::string buf(static_cast<size_t>(LenPage) * 2, '\0');
    writeU32LE(buf, 4, LenPage);
    writeU32LE(buf, 8, 1);   // num_tables
    writeU32LE(buf, 20, 5);  // sequence
    writeU32LE(buf, 28, static_cast<uint32_t>(Pdb::PAGE_TYPE_TRACKS));
    writeU32LE(buf, 36, 1);
    writeU32LE(buf, 40, 1);

    size_t page1 = LenPage * 1;
    writeU32LE(buf, page1 + 4, 1);
    writeU32LE(buf, page1 + 8, static_cast<uint32_t>(Pdb::PAGE_TYPE_TRACKS));
    writeU32LE(buf, page1 + 12, 1);
    writeU32LE(buf, page1 + 16, 5);
    buf[page1 + 27] = static_cast<char>(0x24);
    uint32_t packed = 1 | (1 << 13);
    buf[page1 + 24] = static_cast<char>(packed & 0xFF);
    buf[page1 + 25] = static_cast<char>((packed >> 8) & 0xFF);
    buf[page1 + 26] = static_cast<char>((packed >> 16) & 0xFF);
    writeU16LE(buf, page1 + LenPage - 4, 0b1);
    writeU16LE(buf, page1 + LenPage - 6, 0);

    constexpr size_t HeapStart = 40;
    constexpr size_t TrackIdFieldOffset = 72;
    constexpr size_t TrackFixedSize = 136;
    constexpr size_t TrackOfsStringsOffset = 94;
    size_t rowStart = page1 + HeapStart;
    writeU32LE(buf, rowStart + TrackIdFieldOffset, 100);

    // analyze_path (ofs_strings index 14) must point at a real,
    // structurally valid device_sql_string -- AnonymizeLibrary's
    // enumeration pass reads it for every track (needed to locate real
    // tracks' ANLZ files), so an unset (zero) offset would have it try
    // to parse a device_sql_string out of the row's own leading fixed
    // bytes instead, with unpredictable results. Empty is fine here
    // since this test never populates any USBANLZ/ files.
    std::string emptyAnalyzePath(1, static_cast<char>(3));  // short_ascii length_and_kind=3 -> 0 text bytes
    buf.replace(rowStart + TrackFixedSize, emptyAnalyzePath.size(), emptyAnalyzePath);
    writeU16LE(buf, rowStart + TrackOfsStringsOffset + 14 * 2, static_cast<uint16_t>(TrackFixedSize));

    std::string titleText = "Real Title";
    std::string title;
    title.push_back(static_cast<char>(((titleText.size() + 1) << 1) | 1));  // short_ascii length_and_kind
    title += titleText;
    size_t titleOffset = TrackFixedSize + emptyAnalyzePath.size();
    buf.replace(rowStart + titleOffset, title.size(), title);
    writeU16LE(buf, rowStart + TrackOfsStringsOffset + 17 * 2, static_cast<uint16_t>(titleOffset));

    // filename (ofs_strings index 19) must be valid too -- the
    // enumeration pass also reads it now, as the correlation key
    // anonymizationFilenamePlaceholder() uses to keep the same real
    // track's obfuscated filename identical across the independently-
    // run rekordbox and Engine anonymizers (see that function's own
    // comment). Deliberately a realistic length (real DJ library
    // filenames are essentially never under ~10 characters) rather than
    // a short synthetic name: the obfuscated replacement needs to fit
    // within this field's own byte capacity on the rekordbox side
    // (PdbRowWriter::overwriteTrackText() is byte-length-preserving), so
    // an unrealistically short original filename here would truncate the
    // hash-derived placeholder differently than the Engine side (which
    // has no such length constraint) and mask exactly the correlation
    // this test exists to prove.
    std::string filenameText = "086_Real Artist Name-Real Track Title.mp3";
    std::string filename;
    filename.push_back(static_cast<char>(((filenameText.size() + 1) << 1) | 1));
    filename += filenameText;
    size_t filenameOffset = titleOffset + title.size();
    buf.replace(rowStart + filenameOffset, filename.size(), filename);
    writeU16LE(buf, rowStart + TrackOfsStringsOffset + 19 * 2, static_cast<uint16_t>(filenameOffset));

    return buf;
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

std::string readRekordboxFilename(const fs::path &pdbPath, uint32_t trackId)
{
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);
    std::string result;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (t && t->id() == trackId) {
                        result = sqlText(t->filename());
                    }
                }
            }
        });
    }
    return result;
}

std::uint16_t readU16(const std::string &buf, size_t offset)
{
    return static_cast<std::uint16_t>(static_cast<unsigned char>(buf[offset]) |
                                       (static_cast<unsigned char>(buf[offset + 1]) << 8));
}

std::uint32_t readU32(const std::string &buf, size_t offset)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(buf[offset + 3])) << 24);
}

// Minimal reader for the format zip_archive_writer.cpp produces --
// used only to get this test's own real-file-format assertions
// (Kaitai/djinterop both need actual files on disk, not in-memory zip
// entries) back onto disk under destDir, mirroring
// zip_archive_writer_test.cpp's own from-scratch parse of the same
// format so this test doesn't just trust the writer's internals.
void extractZip(const fs::path &zipPath, const fs::path &destDir)
{
    std::string bytes = readFile(zipPath);
    assert(bytes.size() >= 22);
    size_t eocdOffset = bytes.size() - 22;
    assert(readU32(bytes, eocdOffset) == 0x06054b50u);
    std::uint16_t entryCount = readU16(bytes, eocdOffset + 10);
    std::uint32_t centralDirOffset = readU32(bytes, eocdOffset + 16);

    size_t cdCursor = centralDirOffset;
    for (int i = 0; i < entryCount; i++) {
        assert(readU32(bytes, cdCursor) == 0x02014b50u);
        std::uint32_t compressedSize = readU32(bytes, cdCursor + 20);
        std::uint32_t uncompressedSize = readU32(bytes, cdCursor + 24);
        std::uint16_t nameLen = readU16(bytes, cdCursor + 28);
        std::uint32_t localOffset = readU32(bytes, cdCursor + 42);
        std::string name = bytes.substr(cdCursor + 46, nameLen);
        cdCursor += 46 + nameLen;

        assert(readU32(bytes, localOffset) == 0x04034b50u);
        std::uint16_t localNameLen = readU16(bytes, localOffset + 26);
        std::uint16_t localExtraLen = readU16(bytes, localOffset + 28);
        size_t dataOffset = localOffset + 30 + localNameLen + localExtraLen;
        std::string compressed = bytes.substr(dataOffset, compressedSize);

        std::string content(uncompressedSize, '\0');
        if (uncompressedSize > 0) {
            z_stream stream{};
            // Deliberately NOT inflateInit2(...)/inflate(...) inside the
            // assert() itself: assert() expands to nothing under NDEBUG
            // (which -DNDEBUG in any non-Debug CMAKE_BUILD_TYPE defines),
            // so the zlib calls would never run at all in a Release
            // build. The zero-filled `content` buffer then got written
            // out verbatim -- same length as the real file, entirely
            // zeros -- and the resulting "Database2/m.db" failed to open
            // later with sqlite's notadb ("file is not a database").
            const int initRc = inflateInit2(&stream, -MAX_WBITS);
            assert(initRc == Z_OK);
            static_cast<void>(initRc);
            stream.next_in = reinterpret_cast<Bytef *>(compressed.data());
            stream.avail_in = static_cast<uInt>(compressed.size());
            stream.next_out = reinterpret_cast<Bytef *>(content.data());
            stream.avail_out = static_cast<uInt>(content.size());
            const int inflateRc = inflate(&stream, Z_FINISH);
            assert(inflateRc == Z_STREAM_END);
            static_cast<void>(inflateRc);
            inflateEnd(&stream);
        }
        writeFile(destDir / seabass::pathFromUtf8(name), content);
    }
}

}  // namespace

// No file under `folder` holds `path`, with either kind of slash.
static void assertNoPathIn(const fs::path &folder, const fs::path &path)
{
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string content = readFile(entry.path());
        for (const std::string &spelled : {seabass::pathToUtf8(path), seabass::pathToGenericUtf8(path)}) {
            if (content.find(spelled) != std::string::npos) {
                std::cerr << seabass::pathToUtf8(entry.path()) << " holds " << spelled << "\n";
                assert(false && "a file in the export holds a path of this computer");
            }
        }
    }
}

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_anonymize_library_test";
    fs::remove_all(root);
    fs::create_directories(root);

    fs::path rekordboxSource = root / "rekordbox_source";
    fs::path engineSource = root / "engine_source" / "Engine Library";
    fs::create_directories(engineSource.parent_path());
    writeFile(rekordboxSource / "rekordbox" / "export.pdb", buildMinimalRekordboxPdb());
    {
        auto db = djinterop::engine::create_database(seabass::pathToUtf8(engineSource));
        djinterop::track_snapshot snapshot;
        snapshot.title = "Real Engine Title";
        snapshot.relative_path = "Contents/086_Real Artist Name-Real Track Title.mp3";  // same real filename as the rekordbox fixture
        db.create_track(snapshot);
    }
    // The play history, which no anonymizer can scrub: it goes out of the
    // export entirely, and the manifest has to say that it did.
    writeFile(engineSource / "Database2" / "hm.db", "real play history: who played what, when");

    // Seabass's rekordbox record and its companion (#368), which name real
    // artists and titles, beside both catalogs: no anonymizer reads the
    // Seabass folder, so neither goes into an export.
    const std::string CompanionSecret = "Companion Real Artist Secret";
    for (const fs::path &stick : {root, engineSource.parent_path()}) {
        writeFile(stick / "Seabass" / "rekordbox-baseline.tsv.gz", "record " + CompanionSecret);
        writeFile(stick / "Seabass" / "rekordbox-baseline-more.tsv.gz",
                  "d\tf\tcontents/x.mp3\t2026-12-24\t" + CompanionSecret + "\tTitle\t1000\n");
    }

    // Both catalogs together.
    {
        fs::path outDir = root / "out_both";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        options.hardware = "CDJ-3000";
        options.notes = "loop points sometimes drift";

        auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(outDir), options);

        // The export verifies itself before zipping and refuses to write
        // the file when it finds a leak, so say what it found rather than
        // failing on a bare succeeded().
        if (!summary.verificationReport.empty()) {
            std::cerr << summary.verificationReport << std::flush;
        }
        assert(!summary.verificationFailed);
        assert(summary.succeeded());
        assert(summary.rekordboxAttempted && summary.rekordboxError.empty());
        assert(summary.engineAttempted && summary.engineError.empty());
        assert(summary.rekordboxTracksAnonymized == 1);
        assert(summary.engineTracksAnonymized == 1);
        assert(summary.outputSizeBytes > 0);
        assert(summary.filesWritten > 0);
        // The size that gets reported is now measured rather than
        // predicted from a fixed ratio -- the prediction was out by more
        // than double on a slimmed export. So this asserts the real file
        // exists and is smaller than the tree it came from, which is the
        // property the estimate was only ever guessing at.
        assert(summary.finalZipBytes > 0);
        assert(summary.finalZipBytes < summary.outputSizeBytes);
        assert(summary.finalZipBytes == fs::file_size(summary.outputZipPath));

        // The staging directory is gone -- everything lives in one zip
        // file now, not a loose tree the caller has to zip themselves.
        assert(!fs::exists(outDir));
        assert(summary.outputZipPath == seabass::pathToUtf8(outDir) + ".zip");
        assert(fs::exists(summary.outputZipPath));
        assert(summary.finalZipBytes > 0);
        assert(summary.finalZipBytes == fs::file_size(summary.outputZipPath));

        assert(summary.manifestText.find("CDJ-3000") != std::string::npos);
        assert(summary.manifestText.find("loop points sometimes drift") != std::string::npos);
        assert(summary.manifestText.find("sebas@kde.org") != std::string::npos);
        assert(summary.manifestText.find("may be published") != std::string::npos);
        // Dropped rather than shipped, and named: a receiver seeing
        // Database2 without an hm.db should be able to read why.
        assert(summary.unanonymizableFilesDropped.size() == 1);
        assert(summary.unanonymizableFilesDropped.front() == "hm.db");
        assert(summary.unanonymizableFilesLeftBehind.empty());
        assert(summary.manifestText.find("Dropped, because nothing in Seabass can anonymize them")
               != std::string::npos);
        assert(summary.manifestText.find("  hm.db\n") != std::string::npos);
        assert(fs::exists(engineSource / "Database2" / "hm.db") && "the source keeps its own copy");
        // Without keepWaveforms the manifest says the detailed waveforms
        // went, and does not claim they stayed.
        assert(summary.manifestText.find("scrolling waveform data rekordbox's own UI uses during")
               != std::string::npos);
        assert(summary.manifestText.find("asked to keep the") == std::string::npos);
        std::cout << "case 1 (both catalogs: succeeds, output is one zip, manifest has hardware/notes/privacy text) OK\n";

        fs::path extracted = root / "out_both_extracted";
        extractZip(summary.outputZipPath, extracted);
        assert(fs::exists(extracted / "rekordbox" / "rekordbox" / "export.pdb"));
        assert(fs::exists(extracted / "engine" / "Database2"));
        assert(!fs::exists(extracted / "engine" / "Database2" / "hm.db") && "and the export really is without it");
        assert(readFile(extracted / "MANIFEST.txt") == summary.manifestText);
        for (const auto &entry : fs::recursive_directory_iterator(extracted)) {
            assert(seabass::pathToUtf8(entry.path().filename()).find("rekordbox-baseline") == std::string::npos
                   && "the record and its companion stay out of the export");
            assert((!entry.is_regular_file() || readFile(entry.path()).find(CompanionSecret) == std::string::npos)
                   && "nothing of them is in it");
        }
        std::cout << "case 1a (zip contents extract back to the expected tree, manifest matches summary.manifestText) OK\n";

        // The one property this whole fixture design exists to prove:
        // the fixture's rekordbox and Engine tracks share the same real
        // filename since they describe the same real stick's same real
        // file -- the two anonymizers ran completely independently, but
        // domain::TrackMatcher's cross-catalog sync matching keys
        // primarily on exactly this field (its own comment: "100% of
        // rekordbox tracks matched their Engine counterpart by path"),
        // so the *obfuscated* filename needs to correlate too (see
        // anonymizationFilenamePlaceholder()'s own comment). A per-run
        // sequential-counter placeholder scheme would make this
        // assertion fail even though nothing about real sync matching
        // itself is broken.
        std::string rekordboxFilename =
            readRekordboxFilename(extracted / "rekordbox" / "rekordbox" / "export.pdb", 100);
        auto engineDb = djinterop::engine::load_database(seabass::pathToUtf8(extracted / "engine"));
        auto engineTracks = engineDb.tracks();
        assert(engineTracks.size() == 1);
        std::string engineFilename = engineTracks[0].filename();
        assert(!rekordboxFilename.empty());
        assert(!engineFilename.empty());
        // PdbRowWriter's byte-length-preserving overwrite right-pads
        // rekordbox's copy with trailing spaces to fill the real
        // filename's original byte capacity (documented behavior, see
        // pdb_row_writer_string_test.cpp) -- domain::TrackMatcher's own
        // normalizeFilename() strips all whitespace before comparing, so
        // that padding is exactly as harmless to real sync matching as
        // it is here once stripped the same way.
        auto stripSpaces = [](std::string s) {
            s.erase(std::remove(s.begin(), s.end(), ' '), s.end());
            return s;
        };
        assert(stripSpaces(rekordboxFilename) == stripSpaces(engineFilename));
        std::cout << "case 1b (same real filename -> same obfuscated filename across independently-run anonymizers) OK\n";
    }

    // A file somebody or a program that syncs folders made: dropped like
    // hm.db, but its name stays out of the manifest.
    {
        const fs::path copied = engineSource / "Database2" / "m (conflicted copy of Winterlaptop).db";
        writeFile(copied, "x");
        const auto summary = AnonymizeLibrary().execute(std::nullopt, seabass::pathToUtf8(engineSource),
                                                        seabass::pathToUtf8(root / "out_conflicted"), AnonymizationOptions{});
        fs::remove(copied);
        assert(summary.succeeded());
        assert(summary.unanonymizableFilesDropped.size() == 2);
        assert(summary.manifestText.find("  hm.db\n") != std::string::npos);
        assert(summary.manifestText.find("Winterlaptop") == std::string::npos);
        assert(summary.manifestText.find("  1 more, not named here") != std::string::npos);
        std::cout << "case 1d (a dropped file's name is only given when no person gave it) OK\n";
    }

    // Of an analysis folder with a name of its own the manifest only says that
    // there was one, and of a section nobody knows how many there were (#613).
    {
        const auto be32 = [](std::size_t value) {
            std::string out;
            for (int shift = 24; shift >= 0; shift -= 8) {
                out.push_back(static_cast<char>((value >> shift) & 0xff));
            }
            return out;
        };
        std::string path;
        for (const char c : std::string("/Contents/Velding/Harbour/Glasstides.mp3")) {
            path += std::string(1, '\0') + c;
        }
        path += std::string(2, '\0');
        const std::string sections = "PPTH" + be32(16) + be32(16 + path.size()) + be32(path.size()) + path
            + "PCOZ" + be32(12) + be32(16) + be32(0);
        const std::string anlz = "PMAI" + be32(28) + be32(28 + sections.size()) + std::string(16, '\0') + sections;
        const fs::path analysis = rekordboxSource / "USBANLZ";
        assert(!fs::exists(analysis));
        writeFile(analysis / "P001" / "00000001" / "ANLZ0000.DAT", anlz);
        writeFile(analysis / "Velding" / "ANLZ0000.DAT", anlz);
        const auto summary = AnonymizeLibrary().execute(seabass::pathToUtf8(rekordboxSource), std::nullopt,
                                                        seabass::pathToUtf8(root / "out_analysis_names"), AnonymizationOptions{});
        fs::remove_all(analysis);
        if (!summary.verificationReport.empty()) {
            std::cerr << summary.verificationReport << std::flush;
        }
        assert(summary.succeeded());
        assert(summary.manifestText.find("  1 more, not named here") != std::string::npos);
        assert(summary.manifestText.find("Left out of the analysis files: 1 section(s)") != std::string::npos);
        assert(summary.manifestText.find("Velding") == std::string::npos);
        const fs::path extracted = root / "out_analysis_names_extracted";
        extractZip(summary.outputZipPath, extracted);
        assert(fs::exists(extracted / "rekordbox" / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"));
        assert(!fs::exists(extracted / "rekordbox" / "USBANLZ" / "Velding"));
        std::cout << "case 1e (what is left out of the analysis files is counted, not named) OK\n";
    }

    // Only rekordbox -- engine side untouched/unattempted.
    {
        fs::path outDir = root / "out_rekordbox_only";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), std::nullopt, seabass::pathToUtf8(outDir), options);

        assert(summary.succeeded());
        assert(summary.rekordboxAttempted);
        assert(!summary.engineAttempted);

        fs::path extracted = root / "out_rekordbox_only_extracted";
        extractZip(summary.outputZipPath, extracted);
        assert(!fs::exists(extracted / "engine"));
        std::cout << "case 2 (rekordbox only: engine catalog never attempted or written) OK\n";
    }

    // keepWaveforms: the manifest says what was kept, and no longer says
    // the waveforms were removed.
    {
        fs::path outDir = root / "out_keep_waveforms";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        options.keepWaveforms = true;
        auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource),
                                       seabass::pathToUtf8(outDir), options);
        if (!summary.verificationReport.empty()) {
            std::cerr << summary.verificationReport << std::flush;
        }
        assert(summary.succeeded());
        assert(summary.manifestText.find("ALSO KEPT as-is, because this export was asked to keep the")
               != std::string::npos);
        assert(summary.manifestText.find(".rgb overview files in OverviewData") != std::string::npos);
        assert(summary.manifestText.find("REMOVED entirely: artwork images and original file paths.")
               != std::string::npos);
        assert(summary.manifestText.find("scrolling waveform data rekordbox's own UI uses during")
               == std::string::npos);
        std::cout << "case 2b (keepWaveforms: the manifest says the waveforms were kept) OK\n";
    }

    // A real failure in one catalog is reflected in succeeded() and the
    // manifest, without crashing the other catalog's run.
    {
        fs::path outDir = root / "out_bad_rekordbox";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        auto summary = useCase.execute(seabass::pathToUtf8(root / "does_not_exist"), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(outDir),
                                        options);

        assert(!summary.succeeded());
        assert(!summary.rekordboxError.empty());
        assert(summary.engineError.empty());
        assert(summary.engineTracksAnonymized == 1);  // the working catalog still completed
        std::cout << "case 3 (one catalog failing doesn't stop the other, and succeeded() reflects it) OK\n";
    }

    // A library whose anonymizer fails halfway must not leave its raw
    // copies in the export (#298): anonymizeRekordboxLibrary copies the
    // real files into the staging folder first and scrubs them later, so
    // after an error some still hold the original data. A rekordbox
    // folder holding only exportExt.pdb fails after that copy (no
    // export.pdb to enumerate), and the fixture's exportExt.pdb holds
    // only placeholder tags, so the verifier's byte sweep waves the
    // never-scrubbed file through.
    {
        const fs::path extFixture = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "exportExt.pdb";
        assert(fs::is_regular_file(extFixture) && "the anonymized exportExt.pdb fixture is missing");
        const fs::path extOnlySource = root / "ext_only_source";
        fs::create_directories(extOnlySource / "rekordbox");
        fs::copy_file(extFixture, extOnlySource / "rekordbox" / "exportExt.pdb");

        fs::path outDir = root / "out_ext_only";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        // The working Engine catalog runs alongside the failing rekordbox
        // one, so a zip is written at all and the check below is not
        // vacuous.
        auto summary = useCase.execute(seabass::pathToUtf8(extOnlySource), seabass::pathToUtf8(engineSource),
                                        seabass::pathToUtf8(outDir), options);

        // The failure is still reported.
        assert(!summary.succeeded());
        assert(summary.rekordboxAttempted);
        assert(!summary.rekordboxError.empty());
        assert(summary.engineError.empty());
        assert(summary.engineTracksAnonymized == 1);  // the working catalog still completed
        // And the misleading second message does not follow it: with the
        // raw copies gone before the verifier runs, there is nothing for
        // it to refuse as "still held real data".
        assert(!summary.verificationFailed);

        // The zip exists (the Engine library succeeded) and holds
        // nothing of the failed rekordbox library.
        assert(!summary.outputZipPath.empty());
        assert(fs::exists(summary.outputZipPath) && "the successful library still produces a zip");
        fs::path extracted = root / "out_ext_only_extracted";
        extractZip(summary.outputZipPath, extracted);
        assert(!fs::exists(extracted / "rekordbox")
               && "a failed library's never-scrubbed copies must not be in the zip");
        assert(fs::exists(extracted / "engine") && "the zip really was read back");
        // Nor does any file in it say where the library or the export was:
        // those paths hold the user's and the stick's name.
        assertNoPathIn(extracted, root);
        assert(summary.rekordboxError.find(seabass::pathToUtf8(root)) != std::string::npos && "the full error is still for the screen");
        std::cout << "case 4 (a failed library's raw staging copies are not in the zip, and the failure is reported) OK\n";
    }

    // The Engine side of the same failure (#298): anonymizeEngineLibrary
    // copies Database2 into its staging folder first and scrubs it later.
    // A source whose Database2 holds only an OverviewData subfolder (kept
    // as derived numbers, no text, so the verifier's byte sweep waves it
    // through) but no m.db fails after that copy, with "no Engine Library
    // found". Without the staging removal, the raw OverviewData copy
    // would land in the zip.
    {
        const fs::path brokenEngineSource = root / "broken_engine_source";
        // Bytes 0x80..0xFF only: no ASCII letters at all, so the byte
        // sweep sees no prose in it.
        std::string rgbBytes(512, '\0');
        for (size_t i = 0; i < rgbBytes.size(); ++i) {
            rgbBytes[i] = static_cast<char>(0x80 + (i % 128));
        }
        writeFile(brokenEngineSource / "Database2" / "OverviewData" / "0001.rgb", rgbBytes);

        fs::path outDir = root / "out_broken_engine";
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        // The working rekordbox catalog runs alongside, so a zip is
        // written and the check below is not vacuous.
        auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(brokenEngineSource),
                                        seabass::pathToUtf8(outDir), options);

        // The failure is still reported.
        assert(!summary.succeeded());
        assert(summary.engineAttempted);
        assert(!summary.engineError.empty());
        assert(summary.rekordboxError.empty());
        assert(!summary.verificationFailed);

        // The zip exists (the rekordbox library succeeded) and holds
        // nothing of the failed Engine library.
        assert(!summary.outputZipPath.empty());
        assert(fs::exists(summary.outputZipPath) && "the successful library still produces a zip");
        fs::path extracted = root / "out_broken_engine_extracted";
        extractZip(summary.outputZipPath, extracted);
        assert(!fs::exists(extracted / "engine")
               && "a failed Engine library's never-scrubbed copies must not be in the zip");
        assert(fs::exists(extracted / "rekordbox") && "the zip really was read back");
        assertNoPathIn(extracted, root);
        assert(summary.engineError.find(seabass::pathToUtf8(root)) != std::string::npos && "the full error is still for the screen");
        std::cout << "case 5 (a failed Engine library's raw staging copies are not in the zip, and the failure is reported) OK\n";
    }

    // The staging folder of a failed library that cannot be removed holds
    // raw copies. No zip is written then, whatever the other library did,
    // and the output folder goes as a whole. If that stays too, it is named.
    {
        const fs::path source = root / "ext_only_source";  // from case 4
        const auto run = [&](const fs::path &outDir, std::function<bool(const fs::path &)> stays) {
            AnonymizeLibrary::folderStaysForTesting() = std::move(stays);
            AnonymizeLibrary useCase;
            auto summary = useCase.execute(seabass::pathToUtf8(source), seabass::pathToUtf8(engineSource),
                                           seabass::pathToUtf8(outDir), AnonymizationOptions{});
            AnonymizeLibrary::folderStaysForTesting() = nullptr;
            assert(!summary.succeeded());
            assert(!summary.rekordboxError.empty());
            assert(!summary.verificationFailed);
            assert(summary.outputZipPath.empty());
            fs::path zip = outDir;
            zip += ".zip";
            assert(!fs::exists(zip) && "no zip while a failed library's raw copies could not be removed");
            return summary;
        };

        const fs::path stuckDir = root / "out_stuck";
        const auto stuck = run(stuckDir, [](const fs::path &) { return true; });
        assert(fs::exists(stuckDir / "rekordbox" / "rekordbox" / "exportExt.pdb") && "the raw copy really stayed");
        assert(stuck.outputError.find(seabass::pathToUtf8(stuckDir)) != std::string::npos);
        assert(stuck.outputError.find("could not be removed") != std::string::npos);

        const fs::path freedDir = root / "out_freed";
        const auto freed = run(freedDir, [&](const fs::path &folder) { return folder != freedDir; });
        assert(!fs::exists(freedDir));
        assert(freed.outputError.empty() && "nothing stayed, so nothing is said to have stayed");
        std::cout << "case 6 (raw copies that cannot be removed: no zip, and the folder is named if it stays) OK\n";
    }

    // Anything thrown once the copies are staged (here a folder where the
    // zip should go) ends as a refused export, not with the staging folder
    // left behind and nobody told.
    {
        const fs::path outDir = root / "out_thrown";
        writeFile(root / "out_thrown.zip" / "in the way", "x");
        AnonymizeLibrary useCase;
        AnonymizationOptions replacing;
        replacing.replaceExistingZip = true;
        AnonymizationSummary summary;
        try {
            summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(outDir), replacing);
        } catch (const std::exception &e) {
            std::cerr << "thrown out of execute(): " << e.what() << "\n";
            assert(false && "execute() reports what went wrong");
        }
        assert(!summary.succeeded());
        assert(summary.outputError.find("out_thrown.zip") != std::string::npos && "what went wrong is said");
        assert(summary.outputZipPath.empty());
        assert(!fs::exists(outDir) && "the staging folder is gone");
        std::cout << "case 7 (an error after staging removes the folder and is reported) OK\n";
    }

    // An output folder this run did not make is never removed: not where
    // making it fails (a file in the way), and not where it cannot even be
    // looked at (on Windows such a path can be a folder full of files).
    {
        writeFile(root / "a file", "x");
        const fs::path tooLong = root / std::string(300, 'n');
        for (const fs::path &outDir : {root / "a file" / "out", tooLong}) {
            std::vector<fs::path> removals;
            AnonymizeLibrary::folderStaysForTesting() = [&](const fs::path &folder) {
                removals.push_back(folder);
                return true;
            };
            AnonymizeLibrary useCase;
            const auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(outDir), AnonymizationOptions{});
            AnonymizeLibrary::folderStaysForTesting() = nullptr;
            assert(removals.empty() && "nothing was asked to be removed");
            assert(!summary.succeeded() && summary.outputZipPath.empty());
            assert(summary.outputError.find(seabass::pathToUtf8(outDir)) != std::string::npos && "the folder is named");
            assert(summary.outputError.find("may still hold copies") == std::string::npos && "nothing was copied");
        }
        assert(fs::exists(root / "a file"));
        std::cout << "case 8 (a folder this run did not make is never removed) OK\n";
    }

    // An output folder that is a link: the library's raw copies would be
    // written into the folder it leads to and stay there, as removing a
    // link removes only the link. Refused before anything is copied, with
    // a separator after the name too.
    if (seabass::testing::diskHoldsNoLinks(root)) {
        std::cout << "case 9 (an output folder that is a link) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path elsewhere = root / "elsewhere";
        fs::create_directories(elsewhere);
        const fs::path link = root / "linked out";
        const std::string linked = seabass::testing::linkFolder(elsewhere, link);
        assert(linked.empty() && "the test needs a link");
        for (const std::string &outDir : {seabass::pathToUtf8(link), seabass::pathToUtf8(link) + "/"}) {
            AnonymizeLibrary useCase;
            const auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), outDir, AnonymizationOptions{});
            assert(fs::is_empty(elsewhere) && "nothing is written through the link");
            assert(!summary.succeeded() && summary.outputZipPath.empty());
            assert(summary.outputError.find("is a link to another folder") != std::string::npos);
            assert(summary.outputError.find(outDir) != std::string::npos);
            assert(fs::exists(link) && "the link is the person's, and stays");
        }
        const std::string unlinked = seabass::testing::unlinkFolder(link);
        assert(unlinked.empty());
        std::cout << "case 9 (an output folder that is a link is refused) OK\n";
    }

    // A file that could not be removed is a failed export, on its own.
    //
    // These are the ones nothing in Seabass can anonymize, which is why
    // they are removed rather than scrubbed -- Engine's hm.db is real
    // titles, artists and paths plus which set each was played in. #35
    // is about that removal being able to fail while the count says it
    // happened; it cannot now, and the manifest says so in capitals.
    // What it did not do was fail: the export was zipped and reported
    // successful, resting entirely on the verifier catching the file
    // independently.
    //
    // Asserted on the summary rather than through a real refused
    // removal, because a refusal cannot be arranged here without also
    // breaking the writes that come before it. What this pins is the
    // decision made once the removal has already reported failure,
    // which is the half that was wrong.
    {
        AnonymizationSummary summary;
        summary.engineAttempted = true;
        summary.engineTracksAnonymized = 1;
        assert(summary.succeeded() && "a clean engine-only run is the baseline for the next assertion");

        assert(summary.refusalReason().empty());

        summary.unanonymizableFilesLeftBehind.push_back("hm.db: Permission denied");
        assert(!summary.succeeded());
        // And it says why, with the file and what to do next.
        const std::string reason = summary.refusalReason();
        assert(reason.find("hm.db: Permission denied") != std::string::npos);
        assert(reason.find("export again") != std::string::npos);
        std::cout << "case 3b (a file that could not be removed fails the export by itself) OK\n";
    }

    // A row whose placeholder could not be written keeps its REAL text,
    // and that fails the export too.
    //
    // This is the sharp edge of the guard added to PdbRowWriter: before
    // it, an unrepresentable placeholder was mangled and written, which
    // at least overwrote the real title. Refusing is the right call --
    // a mangled placeholder is corruption -- but it means the field
    // keeps what was already in it, and in an anonymizer that is the
    // DJ's own text. The caller that ignores the answer is the one that
    // ships the leak, so the caller no longer ignores it.
    {
        AnonymizationSummary summary;
        summary.rekordboxAttempted = true;
        summary.rekordboxTracksAnonymized = 1;
        assert(summary.succeeded() && "a clean rekordbox-only run is the baseline for the next assertion");

        summary.rowsNotAnonymized.push_back("track row 42 (replacement text refused)");
        assert(!summary.succeeded());
        assert(summary.refusalReason().find("track row 42 (replacement text refused)") != std::string::npos);
        assert(summary.refusalReason().find("more") == std::string::npos);

        // Both reasons at once, and a long list is cut with its count.
        for (int i = 0; i < 12; ++i) {
            summary.rowsNotAnonymized.push_back("album row " + std::to_string(i));
        }
        summary.unanonymizableFilesLeftBehind.push_back("hm.db: Permission denied");
        const std::string both = summary.refusalReason();
        assert(both.find("album row 8") != std::string::npos);
        assert(both.find("album row 9") == std::string::npos);
        assert(both.find("and 3 more") != std::string::npos);
        assert(both.find("hm.db") != std::string::npos);
        std::cout << "case 3c (a row that kept its real text fails the export by itself) OK\n";
    }

    // An Engine track that was refused keeps real text, its cue labels at
    // the least, which no check reads back: that fails the export too.
    {
        AnonymizationSummary summary;
        summary.engineAttempted = true;
        summary.engineTracksAnonymized = 1;
        summary.engineTracksRefused = 2;
        summary.engineFirstRefusalReason = "the cue blob is damaged";
        assert(!summary.succeeded());
        const std::string reason = summary.refusalReason();
        assert(reason.find("2 track(s)") != std::string::npos);
        assert(reason.find("the cue blob is damaged") != std::string::npos);
        std::cout << "case 3d (a refused Engine track fails the export by itself) OK\n";
    }

    // The output directory is created and, at the end, removed. One that
    // already exists with content is therefore refused before anything
    // is written: a user naming their music folder as the "zip path"
    // must not get it zipped and deleted.
    {
        fs::path outDir = root / "out_existing";
        fs::create_directories(outDir / "keep");
        writeFile(outDir / "keep" / "precious.txt", "do not delete");
        AnonymizeLibrary useCase;
        AnonymizationOptions options;
        auto summary = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(outDir), options);
        assert(!summary.succeeded());
        assert(!summary.outputError.empty());
        assert(!summary.rekordboxAttempted && !summary.engineAttempted);
        assert(fs::exists(outDir / "keep" / "precious.txt"));
        assert(!fs::exists(root / "out_existing.zip"));

        // Inside the library being read, or swallowing it: refused too.
        auto inside = useCase.execute(seabass::pathToUtf8(rekordboxSource), std::nullopt, seabass::pathToUtf8(rekordboxSource / "anon"), options);
        assert(!inside.succeeded() && inside.outputError.find("overlaps") != std::string::npos);
        assert(!fs::exists(rekordboxSource / "anon"));
        auto swallowing = useCase.execute(seabass::pathToUtf8(rekordboxSource), std::nullopt, seabass::pathToUtf8(rekordboxSource.parent_path()), options);
        assert(!swallowing.succeeded() && swallowing.outputError.find("overlaps") != std::string::npos);

        // An existing but empty directory is fine.
        fs::path emptyDir = root / "out_empty";
        fs::create_directories(emptyDir);
        auto ok = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(emptyDir), options);
        assert(ok.outputError.empty());

        // The zip that is there now is another export's: a second one under
        // the same name leaves it, unless the person agreed.
        const fs::path zip = root / "out_empty.zip";
        assert(AnonymizeLibrary::zipIsThere(emptyDir) && AnonymizeLibrary::zipPathFor(emptyDir) == zip);
        writeFile(zip, "an earlier export");
        auto again = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(emptyDir), options);
        assert(!again.succeeded() && again.outputError.find("is there already") != std::string::npos);
        assert(fs::file_size(zip) == std::string("an earlier export").size() && !fs::exists(emptyDir));
        AnonymizationOptions replacing = options;
        replacing.replaceExistingZip = true;
        auto replaced = useCase.execute(seabass::pathToUtf8(rekordboxSource), seabass::pathToUtf8(engineSource), seabass::pathToUtf8(emptyDir), replacing);
        assert(replaced.succeeded() && replaced.finalZipBytes > 100);
        std::cout << "case: an existing non-empty output directory is refused, an empty one accepted OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
