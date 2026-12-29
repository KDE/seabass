// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #293, follow-up: a backup with one wrong byte stays as usable as it
// is today. Zip64Reader::readEntryToString checks the CRC (covers, and every
// code path that changes an archive), but restore, browsing, the backup
// history and the analysis-file source read unchecked, so one damaged byte
// does not take them away. The writers (backup update, compact, vacuum)
// still refuse a manifest whose CRC is wrong, but when the damaged text
// still parses they say the backup can still be restored, never "cannot be
// recovered".
//
// The "wrong CRC, still parses" case is made by flipping one byte of the
// central directory's CRC field for the STORED manifest entry: the entry's
// data is intact (a manifest's own #sha256 trailer means a flipped data
// byte can never still parse), but the checked read reports a mismatch.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/open_stick_backup.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_backup/archive_anlz_source.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::stick_backup;
using seabass::application::BackupStick;
using seabass::application::CompactStickBackup;
using seabass::application::ManageStickBackups;
using seabass::application::OpenStickBackup;
using seabass::application::RestoreStickBackup;
using seabass::application::VacuumStickBackup;
using seabass::infrastructure::rekordbox::KaitaiRekordboxReader;

namespace
{

// What the writers must say when the manifest's CRC is wrong but its text
// still parses: never "Delete it from Manage Backups", never "cannot be
// recovered" -- all the music is still in there.
constexpr const char *SoftRefusal =
    "This backup's list of files is damaged, so Seabass does not change it. It can still be restored.";
constexpr const char *NewArchiveHint = "Back this stick up under another name in Full Stick Backup to start a new one.";

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeFile(const fs::path &p, const std::string &content)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
}

std::size_t fileCount(const fs::path &root)
{
    std::size_t count = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            ++count;
        }
    }
    return count;
}

seabass::application::BackupStickOptions backupOptionsFor(const fs::path &stick, const fs::path &archive)
{
    seabass::application::BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid-TOURSTICK";
    options.stickLabel = "TOURSTICK";
    options.readLibraryFingerprint = [] { return std::string(); };
    return options;
}

// One changed byte in the central directory's CRC field of `index`: the
// entry's data is untouched, but the checked read reports a mismatch. The
// fixed part of a central directory record is 46 bytes, the CRC32 at +16.
std::string withCentralCrcByteFlipped(const std::string &bytes, const Zip64Reader &reader, std::size_t index)
{
    const std::string &name = reader.entries()[index].name;
    const auto namePos = bytes.rfind(name);
    assert(namePos != std::string::npos && namePos >= 46);
    const std::size_t recordStart = namePos - 46;
    assert(static_cast<unsigned char>(bytes[recordStart]) == 0x50 && static_cast<unsigned char>(bytes[recordStart + 1]) == 0x4b
           && static_cast<unsigned char>(bytes[recordStart + 2]) == 0x01
           && static_cast<unsigned char>(bytes[recordStart + 3]) == 0x02);
    std::string out = bytes;
    out[recordStart + 16] = static_cast<char>(static_cast<unsigned char>(out[recordStart + 16]) ^ 0x01);
    return out;
}

// One changed byte inside a STORED entry's data.
std::string withDataByteFlipped(const std::string &bytes, const Zip64Reader &reader, std::size_t index, std::size_t within)
{
    std::string out = bytes;
    const std::size_t at = static_cast<std::size_t>(reader.dataOffset(index)) + within;
    assert(at < out.size());
    out[at] = static_cast<char>(static_cast<unsigned char>(out[at]) ^ 0x01);
    return out;
}

// One byte of the CRC in the entry's central directory record changed: the
// entry's data and its manifest row are right, the record is not.
std::string withDirectoryCrcFlipped(const std::string &bytes, const Zip64Reader &reader, std::size_t index)
{
    std::string out = bytes;
    const std::size_t name = out.find(reader.entries()[index].name, static_cast<std::size_t>(reader.layout().centralDirectoryOffset));
    assert(name != std::string::npos && out.compare(name - 46, 4, "PK\x01\x02") == 0);
    const std::size_t at = name - 46 + 16;
    out[at] = static_cast<char>(static_cast<unsigned char>(out[at]) ^ 0x01);
    return out;
}

struct CueDigest
{
    std::string trackSourceId;
    std::string detail;
};

std::vector<CueDigest> digestOf(KaitaiRekordboxReader &reader)
{
    std::vector<CueDigest> out;
    for (const auto &track : reader.readAll()) {
        CueDigest d;
        d.trackSourceId = track.sourceId;
        for (const auto &cue : track.cues) {
            d.detail += (cue.kind == seabass::domain::CuePoint::Kind::Hot ? "hot" : "mem");
            d.detail += ":" + std::to_string(cue.hotCueNumber) + "@" + std::to_string(cue.positionMs) + ":" + cue.color
                        + (cue.isLoop ? ":loop" : "") + ";";
        }
        out.push_back(std::move(d));
    }
    return out;
}

bool digestsEqual(const std::vector<CueDigest> &a, const std::vector<CueDigest> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].trackSourceId != b[i].trackSourceId || a[i].detail != b[i].detail) {
            return false;
        }
    }
    return true;
}

std::string cueDigestOfRoot(const fs::path &pioneerRoot)
{
    KaitaiRekordboxReader reader(seabass::pathToUtf8(pioneerRoot));
    std::string out;
    for (const auto &d : digestOf(reader)) {
        out += d.trackSourceId + "{" + d.detail + "}";
    }
    return out;
}

// A hand-written archive of the whole fixture PIONEER folder, every entry
// STORED, so a single changed byte in any of them is a pure CRC mismatch
// (a deflated entry would mostly fail in inflate first, proving nothing
// about the CRC). `manifestText` overrides the manifest's bytes and
// `manifestEntryName` its entry name, so a test can build an archive
// without a manifest entry or with one a newer Seabass wrote.
void writeStoredArchiveOf(const fs::path &archivePath, const fs::path &pioneerRoot,
                          const std::string &manifestText = std::string(),
                          std::string manifestEntryName = std::string(ManifestEntryName))
{
    PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    for (const auto &entry : fs::recursive_directory_iterator(pioneerRoot)) {
        const std::string name = "PIONEER/" + seabass::pathToGenericUtf8(fs::relative(entry.path(), pioneerRoot));
        if (entry.is_directory()) {
            writer.addDirectory(name + "/", 1);
            continue;
        }
        Zip64Writer::EntrySink sink = writer.beginFile(name, 1, Compression::Store);
        const std::string content = readFile(entry.path());
        sink.write(zip::bytesOf(std::string_view(content)));
        sink.finish();
    }
    std::string text = manifestText;
    if (text.empty()) {
        BackupManifest manifest;
        manifest.stickIdentifier = "uuid-open-test";
        manifest.stickLabel = "TOURSTICK";
        manifest.status = BackupStatus::Complete;
        manifest.createdAtUnix = 1'757'000'000;
        text = manifest.serialize();
    }
    writer.finish(text, std::move(manifestEntryName), 1);
}

// A first backup of the fixture's Pioneer folder whose manifest describes exactly its entries (a row for each,
// the entry's own size, time and CRC), with the stick and label of `like` and the file times `like` has for the
// same paths, so that a run against the stick finds those files unchanged and carries them. `skewedRow`, when not
// empty, is the one row whose CRC is not its entry's (a field the stat diff against the stick does not look at):
// the one fault in the archive, the entries all whole.
void writeConsistentFirstBackup(const fs::path &archivePath, const fs::path &pioneerRoot, const BackupManifest &like,
                                const std::string &skewedRow)
{
    std::unordered_map<std::string, std::int64_t> times;
    for (const ManifestRow &row : like.rows) {
        times[row.path] = row.mtimeUnix;
    }
    const auto timeOf = [&](const std::string &path) {
        const auto found = times.find(path);
        return found == times.end() ? std::int64_t(1) : found->second;
    };
    const auto writeArchive = [&](const fs::path &out, const std::string &manifestText) {
        PosixArchiveFile file(out, PosixArchiveFile::OpenMode::ReadWrite);
        Zip64Writer writer(file, {});
        for (const auto &entry : fs::recursive_directory_iterator(pioneerRoot)) {
            const std::string path = "PIONEER/" + seabass::pathToGenericUtf8(fs::relative(entry.path(), pioneerRoot));
            if (entry.is_directory()) {
                writer.addDirectory(path + "/", timeOf(path));
                continue;
            }
            Zip64Writer::EntrySink sink = writer.beginFile(path, timeOf(path), Compression::Store);
            const std::string content = readFile(entry.path());
            sink.write(zip::bytesOf(std::string_view(content)));
            sink.finish();
        }
        writer.finish(manifestText, std::string(ManifestEntryName), like.createdAtUnix);
    };
    BackupManifest manifest = like;
    manifest.rows.clear();
    fs::path draft = archivePath;
    draft += ".draft";
    writeArchive(draft, manifest.serialize());
    {
        PosixArchiveFile file(draft, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        for (const CentralEntry &entry : reader.entries()) {
            if (entry.name == ManifestEntryName) {
                continue;
            }
            ManifestRow row;
            row.kind = entry.isDirectory ? ManifestRow::Kind::Directory : ManifestRow::Kind::File;
            row.path = entry.isDirectory ? entry.name.substr(0, entry.name.size() - 1) : entry.name;
            row.size = entry.size;
            row.mtimeUnix = entry.mtimeUnix;
            row.crc32 = entry.crc32;
            if (row.path == skewedRow) {
                row.crc32 ^= 1;
            }
            manifest.rows.push_back(row);
        }
    }
    fs::remove(draft);
    writeArchive(archivePath, manifest.serialize());
}

// The manifest's own text with the format version in its header replaced
// by one this Seabass does not know, and the #sha256 trailer recomputed
// over the new body, so a parse reaches the version check and fails there
// with "unsupported manifest version" -- the signature of a newer Seabass.
std::string withManifestVersion(const std::string &manifestText, const std::string &version)
{
    const std::size_t trailerNewline = manifestText.rfind('\n', manifestText.size() - 2);
    assert(trailerNewline != std::string::npos);
    const std::string body = manifestText.substr(0, trailerNewline + 1);
    const std::size_t firstTab = body.find('\t');
    const std::size_t secondTab = body.find('\t', firstTab + 1);
    assert(firstTab != std::string::npos && secondTab != std::string::npos);
    std::string out = body.substr(0, firstTab + 1) + version + body.substr(secondTab);
    out += "#sha256\t" + seabass::infrastructure::hashing::toHex(seabass::infrastructure::hashing::Sha256::of(out));
    out += '\n';
    return out;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: backup_damaged_manifest_test <anonymized_library dir>\n";
        return 2;
    }
    const fs::path fixturePioneer = fs::path(argv[1]) / "rekordbox";
    assert(fs::exists(fixturePioneer / "rekordbox" / "export.pdb"));

    const fs::path scratch = seabass::testing::scratchRoot() / "backup-damaged-manifest-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const fs::path browseCache = seabass::infrastructure::paths::localBrowsedBackupsDir();
    fs::create_directories(browseCache);

    // A real stick and a real backup of it, made by BackupStick itself.
    const fs::path stick = scratch / "stick";
    fs::create_directories(stick);
    fs::copy(fixturePioneer, stick / "PIONEER", fs::copy_options::recursive);
    writeFile(stick / "Contents" / "track.mp3", std::string(64 * 1024, '\x01'));
    const fs::path zipPath = scratch / "TOURSTICK.zip";
    const auto options = backupOptionsFor(stick, zipPath);
    const auto made = BackupStick::execute(options);
    assert(made.status == seabass::application::BackupOutcomeStatus::Complete);
    const std::string pristine = readFile(zipPath);

    auto pristineFile = std::make_unique<PosixArchiveFile>(zipPath, PosixArchiveFile::OpenMode::ReadOnly);
    auto pristineReader = std::make_unique<Zip64Reader>(Zip64Reader::open(*pristineFile));
    const std::size_t manifestIndex = *pristineReader->findEntry(ManifestEntryName);
    assert(pristineReader->entries()[manifestIndex].method == zip::MethodStore && "the manifest is STORED");
    const std::string pristineManifestText = pristineReader->readEntryToString(manifestIndex);

    const fs::path damagedDir = scratch / "damaged";
    fs::create_directories(damagedDir);

    // ---- The manifest's CRC is wrong, its text still parses ------------
    //
    // One byte of the central directory's CRC field changed: the checked
    // read throws, the unchecked one returns the intact text, which parses.
    const std::string crcDamaged = withCentralCrcByteFlipped(pristine, *pristineReader, manifestIndex);
    const fs::path crcDamagedPath = damagedDir / "crc.zip";
    writeFile(crcDamagedPath, crcDamaged);
    {
        PosixArchiveFile file(crcDamagedPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        const auto idx = *reader.findEntry(ManifestEntryName);
        bool threw = false;
        try {
            reader.readEntryToString(idx);
        } catch (const ArchiveFormatError &) {
            threw = true;
        }
        assert(threw && "the checked read reports the wrong CRC");
        const auto unchecked = BackupManifest::parse(reader.readEntryToStringUnchecked(idx));
        assert(unchecked && "the unchecked read still parses");
        std::cout << "case 1 (wrong CRC: checked throws, unchecked parses) OK\n";
    }

    // Described and listed as today.
    {
        const auto description = RestoreStickBackup::describe(crcDamagedPath);
        assert(description.error.empty() && !description.newerVersion);
        assert(description.stickLabel == "TOURSTICK");
        const auto listed = ManageStickBackups::list(damagedDir, "");
        assert(listed.size() == 1 && listed[0].description.error.empty());
        assert(listed[0].description.stickLabel == "TOURSTICK");
        std::cout << "case 2 (described and listed as today) OK\n";
    }

    // Restores all files.
    {
        const fs::path target = scratch / "target-crc";
        fs::create_directories(target);
        seabass::application::RestoreOptions ro;
        ro.archivePath = crcDamagedPath;
        ro.targetRoot = target;
        ro.exact = false;
        ro.freeSpaceMarginBytes = 0;
        const auto summary = RestoreStickBackup::execute(ro);
        if (summary.status != seabass::application::RestoreSummary::Status::Restored) {
            std::cerr << "restore status " << static_cast<int>(summary.status) << ": " << summary.message << "\n";
        }
        assert(summary.status == seabass::application::RestoreSummary::Status::Restored);
        assert(summary.writeErrors.empty() && summary.rejected.empty());
        // Every file the backup holds (the stick's -shm sidecar is excluded
        // from backups on purpose, so count the manifest's file rows).
        const auto manifest = *BackupManifest::parse(pristineReader->readEntryToString(manifestIndex));
        std::size_t manifestFiles = 0;
        for (const ManifestRow &row : manifest.rows) {
            if (row.kind != ManifestRow::Kind::Directory) {
                ++manifestFiles;
            }
        }
        if (summary.filesWritten != manifestFiles) {
            std::cerr << "filesWritten " << summary.filesWritten << " vs manifest file rows " << manifestFiles << "\n";
        }
        assert(summary.filesWritten == manifestFiles);
        assert(readFile(target / "PIONEER" / "rekordbox" / "export.pdb") == readFile(fixturePioneer / "rekordbox" / "export.pdb"));
        assert(readFile(target / "Contents" / "track.mp3") == std::string(64 * 1024, '\x01'));
        std::cout << "case 3 (restores all " << summary.filesWritten << " files) OK\n";
    }

    // Browsing works, with identical cues.
    {
        const fs::path cache = browseCache / "crc-damaged";
        const auto opened = OpenStickBackup::execute(crcDamagedPath, cache);
        assert(opened.error.empty());
        assert(opened.stickLabel == "TOURSTICK");
        const fs::path pristineCache = browseCache / "pristine";
        const auto openedPristine = OpenStickBackup::execute(zipPath, pristineCache);
        assert(openedPristine.error.empty());
        assert(opened.filesExtracted == openedPristine.filesExtracted);
        const std::string fromFolder = cueDigestOfRoot(fixturePioneer);
        assert(!fromFolder.empty());
        assert(cueDigestOfRoot(cache / "PIONEER") == fromFolder);
        // Browsing keeps the archive open until the backup is closed. Closed here as the app does it: on a
        // FAT32 or exFAT stick on Windows an open file's folder can not be removed at the end.
        const auto browsed = seabass::infrastructure::local::browsedBackupArchive(cache);
        assert(browsed && "the cache names the archive it was opened from");
        seabass::infrastructure::rekordbox::forgetArchiveSource(seabass::pathToUtf8(*browsed));
        std::cout << "case 4 (browsing works, cues identical) OK\n";
    }

    // Backup update, compact and vacuum refuse, with the new text, and
    // leave the archive byte-identical.
    {
        const auto damagedOptions = backupOptionsFor(stick, crcDamagedPath);
        const auto preview = BackupStick::preview(damagedOptions);
        assert(preview.error.find(SoftRefusal) != std::string::npos);
        assert(preview.error.find(NewArchiveHint) != std::string::npos);
        assert(preview.error.find("Delete it from Manage Backups") == std::string::npos);
        assert(preview.error.find("cannot be recovered") == std::string::npos);
        const auto outcome = BackupStick::execute(damagedOptions);
        assert(outcome.status == seabass::application::BackupOutcomeStatus::Failed);
        assert(outcome.message.find(SoftRefusal) != std::string::npos);
        assert(outcome.message.find(NewArchiveHint) != std::string::npos);
        assert(outcome.message.find("Delete it from Manage Backups") == std::string::npos);
        assert(outcome.message.find("cannot be recovered") == std::string::npos);

        const auto compactPre = CompactStickBackup::preflight(crcDamagedPath);
        assert(compactPre.error.find(SoftRefusal) != std::string::npos);
        assert(compactPre.error.find("cannot be recovered") == std::string::npos);
        seabass::application::CompactStickBackupOptions compactOptions;
        compactOptions.archivePath = crcDamagedPath;
        const auto compactOut = CompactStickBackup::execute(compactOptions);
        assert(compactOut.status == seabass::application::CompactionOutcome::Status::Failed);
        assert(compactOut.message.find(SoftRefusal) != std::string::npos);

        const auto vacuumPre = VacuumStickBackup::preflight(crcDamagedPath);
        assert(vacuumPre.error.find(SoftRefusal) != std::string::npos);
        assert(vacuumPre.error.find("cannot be recovered") == std::string::npos);
        seabass::application::VacuumStickBackupOptions vacuumOptions;
        vacuumOptions.archivePath = crcDamagedPath;
        const auto vacuumOut = VacuumStickBackup::execute(vacuumOptions);
        assert(vacuumOut.status == seabass::application::VacuumOutcome::Status::Failed);
        assert(vacuumOut.message.find(SoftRefusal) != std::string::npos);

        PosixArchiveFile file(crcDamagedPath, PosixArchiveFile::OpenMode::ReadOnly);
        std::string verifyError;
        assert(!verifyArchiveTail(file, 0, &verifyError));
        assert(verifyError.find("cannot be recovered") == std::string::npos);
        // With the entry loop starting past the manifest (as recovery's call
        // does when the journal's preLength is the whole file), the manifest
        // branch itself runs: it reads the manifest unchecked, so a wrong CRC
        // whose text still parses verifies, as on a plain open.
        const std::uint64_t pastManifest = pristineReader->entries()[manifestIndex].localHeaderOffset + 1;
        assert(verifyArchiveTail(file, pastManifest, &verifyError));

        assert(readFile(crcDamagedPath) == crcDamaged && "every refusal left the archive byte-identical");
        std::cout << "case 5 (update, compact, vacuum refuse with the new text; archive byte-identical) OK\n";
    }

    // ---- The manifest's own bytes changed: today's text -----------------
    //
    // One flipped byte in the STORED manifest's data: it does not parse even
    // unchecked (the #sha256 trailer covers the body), so the refusal keeps
    // today's wording.
    {
        const std::string dataDamaged = withDataByteFlipped(pristine, *pristineReader, manifestIndex, 10);
        const fs::path dataDamagedPath = damagedDir / "data.zip";
        writeFile(dataDamagedPath, dataDamaged);
        PosixArchiveFile file(dataDamagedPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        const auto idx = *reader.findEntry(ManifestEntryName);
        bool threw = false;
        try {
            reader.readEntryToString(idx);
        } catch (const ArchiveFormatError &) {
            threw = true;
        }
        assert(threw);
        assert(!BackupManifest::parse(reader.readEntryToStringUnchecked(idx)));

        const auto description = RestoreStickBackup::describe(dataDamagedPath);
        assert(!description.error.empty() && !description.newerVersion);

        const auto damagedOptions = backupOptionsFor(stick, dataDamagedPath);
        const auto outcome = BackupStick::execute(damagedOptions);
        assert(outcome.status == seabass::application::BackupOutcomeStatus::Failed);
        assert(outcome.message.find("the existing backup archive's manifest is damaged: CRC mismatch in") != std::string::npos);
        assert(outcome.message.find("Delete it from Manage Backups") != std::string::npos);
        assert(readFile(dataDamagedPath) == dataDamaged);
        std::cout << "case 6 (a manifest that does not parse keeps today's text) OK\n";
    }

    // ---- One changed byte in one catalog file: still opens for browsing --
    {
        const fs::path stored = scratch / "stored.zip";
        writeStoredArchiveOf(stored, fixturePioneer);
        PosixArchiveFile storedFile(stored, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader storedReader = Zip64Reader::open(storedFile);
        const auto pdbIndex = *storedReader.findEntry("PIONEER/rekordbox/export.pdb");
        assert(storedReader.entries()[pdbIndex].method == zip::MethodStore);
        const std::string catalogDamaged = withDataByteFlipped(readFile(stored), storedReader, pdbIndex, 500);
        const fs::path catalogDamagedPath = scratch / "catalog-damaged.zip";
        writeFile(catalogDamagedPath, catalogDamaged);

        const fs::path cache = browseCache / "catalog-damaged";
        const auto opened = OpenStickBackup::execute(catalogDamagedPath, cache);
        assert(opened.error.empty());
        assert(opened.stickLabel == "TOURSTICK");
        const fs::path pristineCache = browseCache / "stored-pristine";
        const auto openedPristine = OpenStickBackup::execute(stored, pristineCache);
        assert(openedPristine.error.empty());
        assert(opened.filesExtracted == openedPristine.filesExtracted && opened.filesExtracted > 0);
        assert(fs::exists(cache / "PIONEER" / "rekordbox" / "export.pdb"));
        std::cout << "case 7 (a damaged catalog still opens for browsing) OK\n";
    }

    // ---- One changed byte in an analysis file's waveform: cues stay ------
    {
        const fs::path stored = scratch / "stored.zip";  // written above, all STORED
        PosixArchiveFile storedFile(stored, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader storedReader = Zip64Reader::open(storedFile);
        // The waveform sections (PWAV, PWV2) live in the .DAT, so that is
        // the entry whose waveform gets one changed byte.
        std::size_t datIndex = 0;
        std::string datName;
        for (std::size_t i = 0; i < storedReader.entries().size(); ++i) {
            if (storedReader.entries()[i].name.ends_with("ANLZ0000.DAT")) {
                datIndex = i;
                datName = storedReader.entries()[i].name;
                break;
            }
        }
        assert(!datName.empty());
        const std::string datContent = storedReader.readEntryToStringUnchecked(datIndex);
        std::size_t waveAt = datContent.find("PWV2");
        if (waveAt == std::string::npos) {
            waveAt = datContent.find("PWAV");
        }
        assert(waveAt != std::string::npos && waveAt + 100 < datContent.size());
        const std::string anlzDamaged = withDataByteFlipped(readFile(stored), storedReader, datIndex, waveAt + 100);
        const fs::path anlzDamagedPath = scratch / "anlz-damaged.zip";
        writeFile(anlzDamagedPath, anlzDamaged);

        auto archiveFile = std::make_shared<PosixArchiveFile>(anlzDamagedPath, PosixArchiveFile::OpenMode::ReadOnly);
        auto reader = std::make_shared<const Zip64Reader>(Zip64Reader::open(*archiveFile));
        auto source = std::make_shared<ArchiveAnlzSource>(reader, "PIONEER/");
        const std::string rel = datName.substr(std::string("PIONEER/").size());
        const auto bytes = source->read(rel);
        assert(bytes.has_value() && "the unchecked read hands the damaged bytes to the parser");
        std::string expected = datContent;
        expected[waveAt + 100] = static_cast<char>(static_cast<unsigned char>(expected[waveAt + 100]) ^ 0x01);
        assert(*bytes == expected);

        KaitaiRekordboxReader onDisk(seabass::pathToUtf8(fixturePioneer));
        KaitaiRekordboxReader fromArchive(seabass::pathToUtf8(fixturePioneer), source);
        const auto expectedDigest = digestOf(onDisk);
        assert(!expectedDigest.empty());
        assert(digestsEqual(digestOf(fromArchive), expectedDigest) && "the damaged waveform cost no cue");
        std::cout << "case 8 (one changed byte in a waveform: cues still there) OK\n";
    }

    // ---- A zip without a manifest entry: the missing-manifest error, no throw ----
    {
        const fs::path noManifest = scratch / "no-manifest.zip";
        writeStoredArchiveOf(noManifest, fixturePioneer, std::string(), "NOT-THE-MANIFEST.txt");
        const std::string before = readFile(noManifest);
        constexpr const char *missingText = "the backup archive's manifest is missing or damaged";
        bool threw = false;
        try {
            const auto compactPre = CompactStickBackup::preflight(noManifest);
            assert(compactPre.error.find(missingText) != std::string::npos);
            seabass::application::CompactStickBackupOptions compactOptions;
            compactOptions.archivePath = noManifest;
            const auto compactOut = CompactStickBackup::execute(compactOptions);
            assert(compactOut.status == seabass::application::CompactionOutcome::Status::Failed);
            assert(compactOut.message.find(missingText) != std::string::npos);
            const auto vacuumPre = VacuumStickBackup::preflight(noManifest);
            assert(vacuumPre.error.find(missingText) != std::string::npos);
            seabass::application::VacuumStickBackupOptions vacuumOptions;
            vacuumOptions.archivePath = noManifest;
            const auto vacuumOut = VacuumStickBackup::execute(vacuumOptions);
            assert(vacuumOut.status == seabass::application::VacuumOutcome::Status::Failed);
            assert(vacuumOut.message.find(missingText) != std::string::npos);
        } catch (const std::exception &e) {
            threw = true;
            std::cerr << "a call threw on a zip without a manifest entry: " << e.what() << "\n";
        }
        assert(!threw && "no call throws: the empty manifest index is never dereferenced");
        assert(readFile(noManifest) == before && "the four calls left the file byte-identical");
        std::cout << "case 9 (no manifest entry: compact and vacuum preflight and execute return the missing-manifest error) OK\n";
    }

    // ---- A journal whose preLength is the whole file, wrong-CRC manifest: ConfirmedComplete ----
    {
        // crcDamagedPath still carries the manifest whose central-directory
        // CRC is wrong but whose text parses.
        JournalRecord record;
        record.preLength = fs::file_size(crcDamagedPath);
        {
            PosixArchiveFile archive(crcDamagedPath, PosixArchiveFile::OpenMode::ReadOnly);
            const auto reader = Zip64Reader::open(archive);
            record.preEocdOffset = reader.layout().endOfCentralDirectoryOffset;
        }
        const fs::path journalPath = journal::journalPathFor(crcDamagedPath);
        {
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        const std::string before = readFile(crcDamagedPath);
        RecoveryOutcome outcome;
        {
            PosixArchiveFile archive(crcDamagedPath, PosixArchiveFile::OpenMode::ReadWrite);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            outcome = recoverOnOpen(archive, journalFile);
        }
        assert(outcome.action == RecoveryOutcome::Action::ConfirmedComplete);
        assert(readFile(crcDamagedPath) == before && "the archive is byte-identical afterwards");
        std::cout << "case 10 (journal with preLength == file size and a wrong-CRC manifest: ConfirmedComplete) OK\n";
    }

    // ---- A newer Seabass's manifest with a wrong CRC keeps its own message ----
    {
        const fs::path newerPath = damagedDir / "newer.zip";
        writeStoredArchiveOf(newerPath, fixturePioneer, withManifestVersion(pristineManifestText, "99"));
        {
            PosixArchiveFile file(newerPath, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            const auto idx = *reader.findEntry(ManifestEntryName);
            writeFile(newerPath, withCentralCrcByteFlipped(readFile(newerPath), reader, idx));
        }
        const std::string before = readFile(newerPath);
        bool threw = false;
        try {
            const auto description = RestoreStickBackup::describe(newerPath);
            assert(!description.error.empty() && description.newerVersion);

            const auto compactPre = CompactStickBackup::preflight(newerPath);
            assert(compactPre.error.find(NewerSeabassBackupMessage) != std::string::npos);
            seabass::application::CompactStickBackupOptions compactOptions;
            compactOptions.archivePath = newerPath;
            const auto compactOut = CompactStickBackup::execute(compactOptions);
            assert(compactOut.status == seabass::application::CompactionOutcome::Status::Failed);
            assert(compactOut.message.find(NewerSeabassBackupMessage) != std::string::npos);
            const auto vacuumPre = VacuumStickBackup::preflight(newerPath);
            assert(vacuumPre.error.find(NewerSeabassBackupMessage) != std::string::npos);
            seabass::application::VacuumStickBackupOptions vacuumOptions;
            vacuumOptions.archivePath = newerPath;
            const auto vacuumOut = VacuumStickBackup::execute(vacuumOptions);
            assert(vacuumOut.status == seabass::application::VacuumOutcome::Status::Failed);
            assert(vacuumOut.message.find(NewerSeabassBackupMessage) != std::string::npos);

            const auto damagedOptions = backupOptionsFor(stick, newerPath);
            const auto preview = BackupStick::preview(damagedOptions);
            assert(preview.error.find(NewerSeabassBackupMessage) != std::string::npos);
            const auto outcome = BackupStick::execute(damagedOptions);
            assert(outcome.status == seabass::application::BackupOutcomeStatus::Failed);
            assert(outcome.message.find(NewerSeabassBackupMessage) != std::string::npos);
        } catch (const std::exception &e) {
            threw = true;
            std::cerr << "a call threw on the newer-version archive: " << e.what() << "\n";
        }
        assert(!threw);
        assert(readFile(newerPath) == before && "every refusal left the file byte-identical");
        std::cout << "case 11 (a newer Seabass's manifest with a wrong CRC keeps its own message) OK\n";
    }

    // ---- A finished first backup, its journal left behind, one byte of one entry damaged ----
    {
        // `pristine` is a first backup: BackupStick::execute made it while
        // no archive existed. Copy it, damage one byte of one STORED
        // entry's data (a pure CRC mismatch), and leave the journal a
        // first backup's begin() writes: preLength 0.
        const fs::path firstPath = damagedDir / "first.zip";
        writeFile(firstPath, pristine);
        std::size_t victimIndex = pristineReader->entries().size();
        for (std::size_t i = 0; i < pristineReader->entries().size(); ++i) {
            const CentralEntry &e = pristineReader->entries()[i];
            if (!e.isDirectory && e.name == "Contents/track.mp3") {
                victimIndex = i;
            }
        }
        assert(victimIndex != pristineReader->entries().size() && "the backup holds Contents/track.mp3");
        const std::string victimName = pristineReader->entries()[victimIndex].name;
        assert(pristineReader->entries()[victimIndex].method == zip::MethodStore && "BackupStick writes STORED entries");
        writeFile(firstPath, withDataByteFlipped(readFile(firstPath), *pristineReader, victimIndex, 10));

        JournalRecord record;  // a first backup begins from nothing
        record.preLength = 0;
        record.preEocdOffset = 0;
        const fs::path journalPath = journal::journalPathFor(firstPath);
        {
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }

        // The Restore page's preview runs before any recovery and must
        // read the same finished first backup as whole: settled on the
        // leftover journal alone it would be the 0-byte generation and
        // fail to open, contradicting the restore that follows it.
        const auto manifest = *BackupManifest::parse(pristineReader->readEntryToString(manifestIndex));
        std::size_t manifestFiles = 0;
        for (const ManifestRow &row : manifest.rows) {
            if (row.kind != ManifestRow::Kind::Directory) {
                ++manifestFiles;
            }
        }
        const fs::path previewTarget = scratch / "target-first-preview";
        fs::create_directories(previewTarget);
        seabass::application::RestoreOptions previewOptions;
        previewOptions.archivePath = firstPath;
        previewOptions.targetRoot = previewTarget;
        previewOptions.exact = false;
        previewOptions.freeSpaceMarginBytes = 0;
        const seabass::application::RestorePreview preview = RestoreStickBackup::preview(previewOptions);
        if (!preview.error.empty()) {
            std::cerr << "preview error: " << preview.error << "\n";
        }
        assert(preview.error.empty() && "the preview opens the kept backup, not the empty settled generation");
        assert(!preview.rollsBackUnfinishedUpdate && "a finished first backup is no unfinished update");
        std::size_t wholeEntries = 0;  // the archive's entries minus its own metadata (the manifest)
        for (const CentralEntry &e : pristineReader->entries()) {
            if (!isArchiveMetadataEntry(e.name)) {
                ++wholeEntries;
            }
        }
        assert(preview.entries == wholeEntries && "the preview counts the whole archive");
        assert(preview.filesToWrite == manifestFiles && "every file of the backup is to write onto an empty target");

        const std::string damaged = readFile(firstPath);
        RecoveryOutcome outcome;
        {
            PosixArchiveFile archive(firstPath, PosixArchiveFile::OpenMode::ReadWrite);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            outcome = recoverOnOpen(archive, journalFile);
        }
        assert(outcome.action == RecoveryOutcome::Action::KeptWithDamagedEntries);
        assert(readFile(firstPath) == damaged && "the archive is kept whole, not cut to 0 bytes");
        assert(outcome.detail.find(victimName) != std::string::npos && "the damaged entry is named");
        {
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadOnly);
            assert(journalFile.size() == 0 && "the journal is cleared");
        }

        // Whatever reads the backup next reports the damaged file: a
        // restore brings back every undamaged entry and names the damaged
        // one, instead of the whole backup being gone.
        const fs::path target = scratch / "target-first";
        fs::create_directories(target);
        seabass::application::RestoreOptions ro;
        ro.archivePath = firstPath;
        ro.targetRoot = target;
        ro.exact = false;
        ro.freeSpaceMarginBytes = 0;
        const auto summary = RestoreStickBackup::execute(ro);
        if (summary.status != seabass::application::RestoreSummary::Status::RestoredWithProblems) {
            std::cerr << "restore status " << static_cast<int>(summary.status) << ": " << summary.message << "\n";
        }
        assert(summary.status == seabass::application::RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1);
        assert(summary.writeErrors[0].find(victimName) != std::string::npos
               && summary.writeErrors[0].find("is damaged (checksum mismatch)") != std::string::npos);
        if (summary.filesWritten != manifestFiles - 1) {
            std::cerr << "filesWritten " << summary.filesWritten << " vs manifest file rows minus the damaged one "
                      << manifestFiles - 1 << "\n";
        }
        assert(summary.filesWritten == manifestFiles - 1 && "every undamaged entry restored");
        assert(preview.filesToWrite == summary.filesWritten + summary.writeErrors.size()
               && "the preview's figure is what the restore then wrote, plus the damaged file it reported");
        assert(readFile(target / "PIONEER" / "rekordbox" / "export.pdb") == readFile(fixturePioneer / "rekordbox" / "export.pdb"));
        assert(!fs::exists(target / "Contents" / "track.mp3") && "the damaged file was not restored");
        std::cout << "case 12 (finished first backup with leftover journal and one damaged byte: kept, damaged file reported) OK\n";
    }

    // ---- The next backup of the same stick mends the kept first backup (review of #299) ----
    // The kept first backup's damaged entry is not carried over as a good one: the stick is unchanged, the
    // damaged file is read from it again, and every entry of the archive verifies afterwards. Also when a
    // restore opened the backup first, which must not use up what says which entries are damaged.
    // The changed byte is in the file's data, or in the CRC its central directory record states: then the record
    // also disagrees with the file's manifest row, which is right.
    for (const int variant : {0, 1, 2, 3}) {
        const bool restoreFirst = variant % 2 == 1;
        const bool inDirectory = variant >= 2;
        const fs::path againPath = damagedDir / (std::string(restoreFirst ? "first-restored-then-backed-up" : "first-backed-up-again")
                                                 + (inDirectory ? "-directory" : "") + ".zip");
        writeFile(againPath, pristine);
        std::size_t victimIndex = pristineReader->entries().size();
        for (std::size_t i = 0; i < pristineReader->entries().size(); ++i) {
            if (!pristineReader->entries()[i].isDirectory && pristineReader->entries()[i].name == "Contents/track.mp3") {
                victimIndex = i;
            }
        }
        assert(victimIndex != pristineReader->entries().size());
        writeFile(againPath, inDirectory ? withDirectoryCrcFlipped(pristine, *pristineReader, victimIndex)
                                         : withDataByteFlipped(pristine, *pristineReader, victimIndex, 10));
        JournalRecord record;  // a first backup begins from nothing
        record.preLength = 0;
        record.preEocdOffset = 0;
        {
            PosixArchiveFile journalFile(journal::journalPathFor(againPath), PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        if (restoreFirst) {
            const fs::path target = scratch / (inDirectory ? "target-first-then-backup-directory" : "target-first-then-backup");
            fs::create_directories(target);
            seabass::application::RestoreOptions ro;
            ro.archivePath = againPath;
            ro.targetRoot = target;
            ro.exact = false;
            ro.freeSpaceMarginBytes = 0;
            if (inDirectory) {
                // The preview decides by the same rule, without the minutes a second whole restore can take.
                const auto preview = RestoreStickBackup::preview(ro);
                assert(preview.error.empty() && !preview.rollsBackUnfinishedUpdate && preview.filesToWrite > 0);
            } else {
                const auto summary = RestoreStickBackup::execute(ro);
                assert(summary.status == seabass::application::RestoreSummary::Status::RestoredWithProblems);
            }
        }
        const auto outcome = BackupStick::execute(backupOptionsFor(stick, againPath));
        if (outcome.status == seabass::application::BackupOutcomeStatus::Failed) {
            std::cerr << "backup of the kept first backup failed: " << outcome.message << "\n";
        }
        assert(outcome.status != seabass::application::BackupOutcomeStatus::Failed);
        bool said = false;
        for (const std::string &warning : outcome.warnings) {
            said = said || warning.find("Contents/track.mp3") != std::string::npos;
        }
        assert(said && "the result says which damaged file was read from the stick again");
        PosixArchiveFile file(againPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        std::size_t unverified = 0;
        for (std::size_t i = 0; i < reader.entries().size(); ++i) {
            if (!reader.entries()[i].isDirectory && !reader.verifyCrc(i)) {
                std::cerr << "still damaged after the next backup: " << reader.entries()[i].name << "\n";
                ++unverified;
            }
        }
        assert(unverified == 0 && "the next backup read the damaged file from the stick again");
        assert(readFile(journal::journalPathFor(againPath)).empty() && "and the journal is gone after it");
        std::cout << "case 12b (" << (restoreFirst ? (inDirectory ? "a restore preview, then " : "a restore, then ") : "") << "the next backup mends the kept first backup"
                  << (inDirectory ? ", damaged in the central directory" : "") << ") OK\n";
    }

    // ---- A mending run that does not finish leaves the next one knowing (review of #299) ----
    // The damaged files of a kept first backup are known from the journal and from nothing else, and the
    // mending run replaces the journal with its own. Cancelled and discarded, or stopped by a crash after
    // its first write, it leaves the backup as it was: the next run must still read the damaged file again.
    for (const int variant : {0, 1, 2, 3}) {
        const bool crash = variant % 2 == 1;
        const bool inDirectory = variant >= 2;
        const fs::path unfinishedPath = damagedDir / (std::string(crash ? "first-mend-crashed" : "first-mend-cancelled")
                                                      + (inDirectory ? "-directory" : "") + ".zip");
        writeFile(unfinishedPath, pristine);
        std::size_t victimIndex = pristineReader->entries().size();
        for (std::size_t i = 0; i < pristineReader->entries().size(); ++i) {
            if (!pristineReader->entries()[i].isDirectory && pristineReader->entries()[i].name == "Contents/track.mp3") {
                victimIndex = i;
            }
        }
        assert(victimIndex != pristineReader->entries().size());
        writeFile(unfinishedPath, inDirectory ? withDirectoryCrcFlipped(pristine, *pristineReader, victimIndex)
                                              : withDataByteFlipped(pristine, *pristineReader, victimIndex, 10));
        JournalRecord record;
        record.preLength = 0;
        record.preEocdOffset = 0;
        {
            PosixArchiveFile journalFile(journal::journalPathFor(unfinishedPath), PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }

        auto options = backupOptionsFor(stick, unfinishedPath);
        seabass::application::CancellationToken cancel;
        int writes = 0;
        if (crash) {
            seabass::application::archiveWriteForTesting = [&writes] {
                if (++writes == 1) {
                    throw std::runtime_error("the process died here");
                }
            };
        } else {
            options.cancel = cancel;
            options.onProgress = [&cancel](const seabass::application::BackupProgress &progress) {
                if (progress.phase == seabass::application::BackupProgress::Phase::Reading) {
                    cancel.cancel();
                }
            };
        }
        try {
            const auto stopped = BackupStick::execute(options);
            std::cout << (crash ? "crashed" : "cancelled") << " mending run: status " << static_cast<int>(stopped.status) << " "
                      << stopped.message << "\n";
            assert(stopped.status != seabass::application::BackupOutcomeStatus::Complete);
        } catch (const std::exception &e) {
            std::cout << "the mending run ended with: " << e.what() << "\n";  // a crash as far as the files go
        }
        seabass::application::archiveWriteForTesting = {};
        assert(fs::file_size(unfinishedPath) >= pristine.size() && "the kept first backup is still there");

        const auto again = BackupStick::execute(backupOptionsFor(stick, unfinishedPath));
        assert(again.status != seabass::application::BackupOutcomeStatus::Failed);
        PosixArchiveFile file(unfinishedPath, PosixArchiveFile::OpenMode::ReadOnly);
        Zip64Reader reader = Zip64Reader::open(file);
        std::size_t unverified = 0;
        for (std::size_t i = 0; i < reader.entries().size(); ++i) {
            if (!reader.entries()[i].isDirectory && !reader.verifyCrc(i)) {
                std::cerr << "still damaged after the second run: " << reader.entries()[i].name << "\n";
                ++unverified;
            }
        }
        assert(unverified == 0 && "a run that did not finish did not make the next one forget the damaged file");
        assert(!fs::exists(journal::damagedListPathFor(unfinishedPath)) && "and the list of damaged files is gone once it is mended");
        // A list left beside a backup that is deleted goes with it (Manage Backups).
        {
            std::ofstream(journal::damagedListPathFor(unfinishedPath)) << "Contents/track.mp3\n";
            const auto deleted = ManageStickBackups::remove(unfinishedPath);
            assert(deleted.status == seabass::application::DeleteStickBackupResult::Status::Deleted);
            assert(!fs::exists(journal::damagedListPathFor(unfinishedPath)) && "a deleted backup leaves no list of damaged files");
        }
        std::cout << "case 12c (" << (crash ? "a crash after the first write" : "a cancelled and discarded run")
                  << " does not make the next backup forget the damaged file"
                  << (inDirectory ? ", damaged in the central directory" : "") << ") OK\n";
    }

    // ---- A first backup that comes to nothing takes a stale list of damaged files with it (review of #299) ----
    {
        const fs::path neverMade = damagedDir / "never-made.zip";
        assert(!fs::exists(neverMade));
        writeFile(journal::damagedListPathFor(neverMade), "Contents/track.mp3\n");  // left by a backup that is gone
        auto options = backupOptionsFor(stick, neverMade);
        seabass::application::CancellationToken cancel;
        options.cancel = cancel;
        options.onProgress = [&cancel](const seabass::application::BackupProgress &progress) {
            if (progress.phase == seabass::application::BackupProgress::Phase::Reading) {
                cancel.cancel();
            }
        };
        auto outcome = BackupStick::execute(options);
        std::cout << "first backup cancelled before a file was done: status " << static_cast<int>(outcome.status) << " " << outcome.message << "\n";
        assert(outcome.pending && "a cancelled run waits to be kept or discarded");
        outcome.pending->discard();
        outcome.pending.reset();
        assert(!fs::exists(neverMade) && "a first backup that came to nothing leaves no archive");
        assert(!fs::exists(journal::damagedListPathFor(neverMade)) && "and no list of damaged files for the next one of that name");
        std::cout << "case 12d (a first backup that comes to nothing removes the list of damaged files) OK\n";
    }

    // ---- A kept first backup whose damage is in the manifest, not in an entry (review of #299) ----
    // verifyArchiveTail names no damaged entry for "an entry the manifest does not list", yet the backup is
    // kept whole all the same. The journal then stays beside it (recoverOnOpen is asked not to clear it), and
    // a run that did not clear it itself would fail at begin() with "journal is not empty", on every backup of
    // that stick from then on.
    {
        const fs::path manifestOnly = damagedDir / "first-manifest-only.zip";
        BackupManifest withoutRows = *BackupManifest::parse(pristineManifestText);
        withoutRows.rows.clear();
        writeStoredArchiveOf(manifestOnly, fixturePioneer, withoutRows.serialize());
        JournalRecord record;
        record.preLength = 0;
        record.preEocdOffset = 0;
        {
            PosixArchiveFile journalFile(journal::journalPathFor(manifestOnly), PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        for (int run = 1; run <= 2; ++run) {
            const auto outcome = BackupStick::execute(backupOptionsFor(stick, manifestOnly));
            if (outcome.status == seabass::application::BackupOutcomeStatus::Failed) {
                std::cerr << "backup " << run << " of the kept first backup failed: " << outcome.message << "\n";
            }
            assert(outcome.status != seabass::application::BackupOutcomeStatus::Failed
                   && "a kept first backup with manifest-only damage can be backed up again, every time");
        }
        std::cout << "case 12e (a kept first backup with damage in the manifest only: two backups in a row) OK\n";
    }

    // ---- A manifest fault, alone or beside damaged entries: no kept archive (review of #299) ----
    // A first backup is kept only when ALL its damage is in entries: the manifest must describe exactly the
    // entries there are. Otherwise nothing names what to read from the stick again, a backup built on it
    // fails every time ("manifest row disagrees with the entry"), and it is cut to nothing as before #299, so
    // the next backup is a fresh first one. Both archives come from the real first backup (`pristine`), so the
    // one fault each is named after is the only one in it.
    for (const int variant : {0, 1}) {
        const char *what = variant == 0 ? "a damaged entry beside another entry's row that disagrees"
                                        : "a row that disagrees with its entry, no entry damaged";
        for (const bool cancelFirst : {false, true}) {
            const fs::path path = damagedDir / (std::string("manifest-fault-") + std::to_string(variant)
                                                + (cancelFirst ? "-cancelled" : "") + ".zip");
            // Every entry whole and every row right but one (DEVSETTING.DAT's CRC is not its entry's): the one
            // fault in the archive. The first variant adds damage in another entry, a changed byte of its data.
            writeConsistentFirstBackup(path, fixturePioneer, *BackupManifest::parse(pristineManifestText),
                                       "PIONEER/DEVSETTING.DAT");
            if (variant == 0) {
                std::string bytes = readFile(path);
                PosixArchiveFile file(path, PosixArchiveFile::OpenMode::ReadOnly);
                Zip64Reader reader = Zip64Reader::open(file);
                std::size_t victim = reader.entries().size();
                for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                    const CentralEntry &entry = reader.entries()[i];
                    if (!entry.isDirectory && entry.name != "PIONEER/DEVSETTING.DAT" && entry.name != "PIONEER/rekordbox/export.pdb"
                        && entry.name != ManifestEntryName
                        && entry.method == zip::MethodStore && entry.size > 4) {
                        victim = i;
                        break;
                    }
                }
                assert(victim != reader.entries().size() && "the fixture has another file to damage");
                bytes = withDataByteFlipped(bytes, reader, victim, 2);
                writeFile(path, bytes);
            }
            {
                // Each variant is what it says: where it is looked at.
                PosixArchiveFile file(path, PosixArchiveFile::OpenMode::ReadOnly);
                std::vector<std::string> damaged;
                bool manifestAgrees = true;
                std::string error;
                assert(!verifyArchiveTail(file, 0, &error, nullptr, &damaged, &manifestAgrees));
                std::cout << "case 12f variant " << variant << ": " << error << "; damaged entries " << damaged.size()
                          << ", manifest " << (manifestAgrees ? "agrees" : "disagrees") << "\n";
                assert(!manifestAgrees && "the manifest disagrees with an entry");
                assert((variant == 0) == !damaged.empty() && "entries are damaged in the first variant only");
            }
            JournalRecord record;
            record.preLength = 0;
            record.preEocdOffset = 0;
            {
                PosixArchiveFile journalFile(journal::journalPathFor(path), PosixArchiveFile::OpenMode::ReadWrite);
                journal::write(journalFile, record);
            }
            if (cancelFirst) {
                // A run that does not commit (cancelled, then discarded) must not leave the next one worse off.
                auto options = backupOptionsFor(stick, path);
                seabass::application::CancellationToken cancel;
                options.cancel = cancel;
                options.onProgress = [&cancel](const seabass::application::BackupProgress &progress) {
                    if (progress.phase == seabass::application::BackupProgress::Phase::Reading) {
                        cancel.cancel();
                    }
                };
                auto stopped = BackupStick::execute(options);
                if (stopped.pending) {
                    stopped.pending->discard();
                    stopped.pending.reset();
                }
            }
            for (int run = 1; run <= 2; ++run) {
                const auto outcome = BackupStick::execute(backupOptionsFor(stick, path));
                if (outcome.status == seabass::application::BackupOutcomeStatus::Failed) {
                    std::cerr << what << (cancelFirst ? ", after a cancelled run" : "") << ": backup " << run << " failed: "
                              << outcome.message << "\n";
                }
                assert(outcome.status != seabass::application::BackupOutcomeStatus::Failed
                       && "a manifest fault on a first backup does not fail the backups after it");
            }
            PosixArchiveFile file(path, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                assert((reader.entries()[i].isDirectory || reader.verifyCrc(i)) && "and the archive it ends with is whole");
            }
            std::cout << "case 12f (" << what << (cancelFirst ? ", a run cancelled and discarded first" : "")
                      << ": two backups in a row) OK\n";
        }
    }

    // ---- preLength 0, but the archive does not open: still cut to nothing ----
    {
        const fs::path garbagePath = damagedDir / "garbage.zip";
        writeFile(garbagePath, std::string(512, '\x7f'));
        JournalRecord record;
        record.preLength = 0;
        record.preEocdOffset = 0;
        const fs::path journalPath = journal::journalPathFor(garbagePath);
        {
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        RecoveryOutcome outcome;
        {
            PosixArchiveFile archive(garbagePath, PosixArchiveFile::OpenMode::ReadWrite);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            outcome = recoverOnOpen(archive, journalFile);
        }
        assert(outcome.action == RecoveryOutcome::Action::RolledBack);
        assert(fs::file_size(garbagePath) == 0 && "the unopenable archive is cut to nothing as before");
        std::cout << "case 13 (preLength 0 archive that does not open: rolled back to 0 bytes) OK\n";
    }

    // ---- preLength 0, the archive opens but its manifest cannot be read: still cut ----
    {
        const fs::path badManifestPath = damagedDir / "badmanifest.zip";
        writeStoredArchiveOf(badManifestPath, fixturePioneer, "this is not a manifest\n");
        JournalRecord record;
        record.preLength = 0;
        record.preEocdOffset = 0;
        const fs::path journalPath = journal::journalPathFor(badManifestPath);
        {
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, record);
        }
        RecoveryOutcome outcome;
        {
            PosixArchiveFile archive(badManifestPath, PosixArchiveFile::OpenMode::ReadWrite);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            outcome = recoverOnOpen(archive, journalFile);
        }
        assert(outcome.action == RecoveryOutcome::Action::RolledBack);
        assert(fs::file_size(badManifestPath) == 0 && "an unreadable manifest still loses the archive, as before");
        std::cout << "case 14 (preLength 0 archive whose manifest cannot be read: rolled back to 0 bytes) OK\n";
    }

    // Windows cannot delete open files: close every archive reader before
    // the cleanup (the reader must go before the file it points at).
    pristineReader.reset();
    pristineFile.reset();

    fs::remove_all(scratch);
    std::cout << "backup_damaged_manifest_test: all cases passed\n";
    return 0;
}
