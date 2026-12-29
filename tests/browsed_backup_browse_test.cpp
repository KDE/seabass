// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Browsing a full stick backup end to end, the three things a DJ expects
// of it that live outside the catalogs (#226): cover art (row and detail
// size), audio playback, and the waveform popup's zoomed view. Opening a
// backup extracts only its catalogs, so all three must be read out of the
// archive: the cover through the archive-backed lookup, the audio as an
// extract in the app's extracts folder (streamed out in chunks, off the
// GUI thread) played from there, the popup's waveform decoded from that
// extract (an Engine track's popup is made from its audio file; the
// fixture's ANLZ files are anonymized down to the preview tag, so no
// rekordbox track has a scrolling waveform to read).
//
// The archive here is built from the anonymized fixture library plus a
// real audio file (at the paths the fixture's catalogs name) and a real
// image (at the path the artwork row names), so every assertion runs on
// data shaped like a real stick's.
//
//   browsed_backup_browse_test <anonymized_library dir> <alignment fixture dir>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QEventLoop>
#include <QImage>
#include <QMediaPlayer>
#include <QStandardItemModel>
#include <QThread>
#include <QTimer>
#include <QVariantList>

#include "hang_limit.hpp"
#include "scratch_path.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "application/use_cases/open_stick_backup.hpp"
#include "gui/async_request.hpp"
#include "gui/cover_cache.hpp"
#ifdef Q_OS_LINUX
#include "gui/mpris_service.hpp"
#endif
#include "gui/playback_controller.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/system/process_liveness.hpp"

namespace fs = std::filesystem;
using seabass::application::OpenStickBackup;
using seabass::gui::PlaybackController;
using seabass::gui::CoverCache;
using seabass::infrastructure::engine::LibdjinteropEngineReader;
using seabass::infrastructure::rekordbox::KaitaiRekordboxReader;
using namespace seabass::infrastructure::stick_backup;

namespace
{

std::string readWholeFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// A full-stick backup of the fixture's two catalog folders (its rekordbox
// folder as PIONEER/, its engine folder as Engine Library/), plus extra
// entries -- the audio files and the artwork file the catalogs name --
// stored uncompressed as a full backup stores a stick's files.
void writeBackupOf(const fs::path &archivePath, const fs::path &fixtureRoot,
                   const std::vector<std::pair<std::string, std::string>> &extraEntries,
                   const std::vector<std::pair<std::string, std::string>> &deflatedEntries = {})
{
    PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    for (const auto &[fixtureSub, archivePrefix] : std::vector<std::pair<std::string, std::string>>{
             {"rekordbox", "PIONEER/"}, {"engine", "Engine Library/"}}) {
        const fs::path root = fixtureRoot / fixtureSub;
        for (const auto &entry : fs::recursive_directory_iterator(root)) {
            const std::string name = archivePrefix + seabass::pathToGenericUtf8(fs::relative(entry.path(), root));
            if (entry.is_directory()) {
                writer.addDirectory(name + "/", 1);
                continue;
            }
            const std::string content = readWholeFile(entry.path());
            Zip64Writer::EntrySink sink = writer.beginFile(name, 1, Compression::Store);
            sink.write(zip::bytesOf(std::string_view(content)));
            sink.finish();
        }
    }
    for (const auto &[entryName, bytes] : extraEntries) {
        Zip64Writer::EntrySink sink = writer.beginFile(entryName, 1, Compression::Store);
        sink.write(zip::bytesOf(std::string_view(bytes)));
        sink.finish();
    }
    for (const auto &[entryName, bytes] : deflatedEntries) {
        Zip64Writer::EntrySink sink = writer.beginFile(entryName, 1, Compression::Deflate);
        sink.write(zip::bytesOf(std::string_view(bytes)));
        sink.finish();
    }

    BackupManifest manifest;
    manifest.stickIdentifier = "uuid-browse-test";
    manifest.stickLabel = "TOURSTICK";
    manifest.status = BackupStatus::Complete;
    manifest.createdAtUnix = 1'757'000'000;
    writer.finish(manifest.serialize(), std::string(ManifestEntryName), 1);
}

// The offset of one entry's central directory record in the archive, by
// walking the records from the central directory's start (46-byte header,
// then name, extra and comment).
std::uint64_t centralEntryOffsetOf(const fs::path &archivePath, const std::string &name)
{
    std::uint64_t at = 0;
    {
        const PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
        const Zip64Reader reader = Zip64Reader::open(file);
        at = reader.layout().centralDirectoryOffset;
        for (std::size_t n = 0; n < reader.entries().size(); ++n) {
            std::ifstream in(archivePath, std::ios::binary);
            std::vector<char> header(zip::CentralDirectoryEntrySize);
            in.seekg(static_cast<std::streamoff>(at));
            in.read(header.data(), static_cast<std::streamsize>(header.size()));
            const std::uint16_t nameLength = zip::readU16(zip::bytesOf(std::string_view(header.data(), header.size())), 28);
            const std::uint16_t extraLength = zip::readU16(zip::bytesOf(std::string_view(header.data(), header.size())), 30);
            const std::uint16_t commentLength = zip::readU16(zip::bytesOf(std::string_view(header.data(), header.size())), 32);
            std::string entryName(nameLength, '\0');
            in.seekg(static_cast<std::streamoff>(at + zip::CentralDirectoryEntrySize));
            in.read(entryName.data(), static_cast<std::streamsize>(nameLength));
            if (entryName == name) {
                return at;
            }
            at += zip::CentralDirectoryEntrySize + nameLength + extraLength + commentLength;
        }
    }
    assert(false && "entry not in the archive");
    return at;
}

// Rewrites the 32-bit compressed-size field of one entry's central
// directory record (offset 20 in the 46-byte header; these test archives
// are far below the 4 GB mark, so the real size sits there, not in the
// zip64 extra field). The archive is the test's own, and damage is what
// is being made here: a smaller value leaves the deflate stream cut
// short ("ended early" while unpacking, after the bytes before it).
void patchCentralCompressedSize(const fs::path &archivePath, const std::string &name, std::uint32_t value)
{
    const std::uint64_t at = centralEntryOffsetOf(archivePath, name) + 20;
    std::fstream file(archivePath, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(at));
    for (int i = 0; i < 4; ++i) {
        file.put(static_cast<char>((value >> (8 * i)) & 0xff));
    }
    assert(file.good());
}

// Rewrites the 32-bit uncompressed-size field of one entry's central
// directory record (offset 24 in the 46-byte header): the length the
// entry claims, which an extract never grows past. The local header
// carries zeros for the sizes (data descriptor), so only the central
// record needs the edit.
void patchCentralUncompressedSize(const fs::path &archivePath, const std::string &name, std::uint32_t value)
{
    const std::uint64_t at = centralEntryOffsetOf(archivePath, name) + 24;
    std::fstream file(archivePath, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(at));
    for (int i = 0; i < 4; ++i) {
        file.put(static_cast<char>((value >> (8 * i)) & 0xff));
    }
    assert(file.good());
}

// Rewrites the 32-bit CRC field of one entry's central directory record
// (offset 16 in the 46-byte header): the entry then unpacks whole but
// fails the CRC check, which is damage.
void patchCentralCrc(const fs::path &archivePath, const std::string &name, std::uint32_t value)
{
    const std::uint64_t at = centralEntryOffsetOf(archivePath, name) + 16;
    std::fstream file(archivePath, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(at));
    for (int i = 0; i < 4; ++i) {
        file.put(static_cast<char>((value >> (8 * i)) & 0xff));
    }
    assert(file.good());
}

// A valid PCM WAV of several minutes, big enough that its extract from
// the archive is still running when the test looks: a 44.1 kHz 16-bit
// stereo file whose samples are a cheap non-zero pattern (the decoder
// does not care what the samples say).
std::string makeBigWavBytes(std::size_t targetBytes)
{
    constexpr std::uint32_t rate = 44100;
    constexpr std::uint16_t channels = 2;
    constexpr std::uint16_t bits = 16;
    constexpr std::uint16_t blockAlign = channels * bits / 8;
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(targetBytes) - 44;
    std::string out;
    out.reserve(targetBytes);
    const auto u32 = [&out](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
        }
    };
    const auto u16 = [&out](std::uint16_t v) {
        for (int i = 0; i < 2; ++i) {
            out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
        }
    };
    out += "RIFF";
    u32(36 + dataBytes);
    out += "WAVE";
    out += "fmt ";
    u32(16);
    u16(1);  // PCM
    u16(channels);
    u32(rate);
    u32(rate * blockAlign);
    u16(blockAlign);
    u16(bits);
    out += "data";
    u32(dataBytes);
    for (std::uint32_t i = 0; i < dataBytes / 2; ++i) {
        u16(static_cast<std::uint16_t>((i * 7) & 0x3fff));
    }
    return out;
}

// A small real image, encoded as PNG (the decoder sniffs the bytes, not
// the name's extension).
std::string makeImageBytes()
{
    QImage image(24, 24, QImage::Format_RGB32);
    image.fill(QColor(0x30, 0x60, 0x90).rgb());
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes.toStdString();
}

// An ID3v2.4 tag whose content is `contentBytes` of filler (a big "cover
// art"): the header's size field is syncsafe, 7 bits a byte.
std::string makeId3v2Tag(std::uint32_t contentBytes)
{
    std::string tag = "ID3";
    tag.push_back(static_cast<char>(4));  // version 2.4
    tag.push_back(static_cast<char>(0));
    tag.push_back(static_cast<char>(0));  // no flags
    for (const int shift : {21, 14, 7, 0}) {
        tag.push_back(static_cast<char>((contentBytes >> shift) & 0x7f));
    }
    tag.append(contentBytes, 'x');
    return tag;
}

// The extracts of this run, in the app's extracts folder
// (paths::localExtractsDir()) -- the on-disk home of a browsed backup's
// audio, not the system temp directory.
std::size_t extractsInExtractsDir()
{
    std::error_code ec;
    std::size_t count = 0;
    const fs::path dir = seabass::infrastructure::paths::localExtractsDir();
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (seabass::pathToUtf8(entry.path().filename()).rfind(seabass::infrastructure::local::ExtractFilePrefix, 0) == 0) {
            ++count;
        }
    }
    return count;
}

// Every extract file of this run in the app's extracts folder.
std::vector<fs::path> extractFiles()
{
    std::vector<fs::path> out;
    std::error_code ec;
    const fs::path dir = seabass::infrastructure::paths::localExtractsDir();
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (seabass::pathToUtf8(entry.path().filename()).rfind(seabass::infrastructure::local::ExtractFilePrefix, 0) == 0) {
            out.push_back(entry.path());
        }
    }
    return out;
}

// The one extract file that is not in `before`: the folder's order is not
// the order the extracts landed in, so the new one is found by name, not
// taken as the last one.
fs::path newExtractSince(const std::vector<fs::path> &before)
{
    for (const auto &file : extractFiles()) {
        if (std::find(before.begin(), before.end(), file) == before.end()) {
            return file;
        }
    }
    assert(false && "no new extract file in the extracts folder");
    return {};
}

// Whether the system temp directory holds any of this run's extracts:
// it must not -- /tmp is RAM on Linux, and an extract there costs its
// size twice.
std::size_t extractsInTempDir()
{
    std::error_code ec;
    std::size_t count = 0;
    const fs::path tmp = fs::temp_directory_path(ec);
    if (ec) {
        return 0;
    }
    for (const auto &entry : fs::directory_iterator(tmp, ec)) {
        if (seabass::pathToUtf8(entry.path().filename()).rfind(seabass::infrastructure::local::ExtractFilePrefix, 0) == 0) {
            ++count;
        }
    }
    return count;
}

// The stick-root-relative entry name of a path the catalog gave out.
std::string entryNameOf(const std::string &path, const fs::path &fixtureRoot)
{
    std::error_code ec;
    const std::string name = seabass::pathToGenericUtf8(fs::relative(path, fixtureRoot, ec));
    assert(!ec && !name.empty());
    return name;
}

// Runs the event loop until `pred` holds or `timeoutMs` passes.
template <typename Pred>
bool waitUntil(Pred pred, int timeoutMs = seabass::tests::HangLimitMs)
{
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    deadline.start(timeoutMs);
    QTimer poll;
    poll.setInterval(10);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (pred()) {
            loop.quit();
        }
    });
    poll.start();
    if (!pred()) {
        loop.exec();
    }
    poll.stop();
    return pred();
}

// Whether anything but the asker has `archive` open: its shared reader is
// kept, or (where the system tells) a file handle of this process is on it.
bool archiveIsHeldOpen(const fs::path &archive)
{
#ifdef Q_OS_LINUX
    std::error_code ec;
    const fs::path file = fs::canonical(archive);
    for (const auto &handle : fs::directory_iterator("/proc/self/fd", ec)) {
        std::error_code gone;
        if (fs::read_symlink(handle.path(), gone) == file && !gone) {
            return true;
        }
    }
#endif
    const auto reader = seabass::infrastructure::rekordbox::sharedArchiveReaderFor(seabass::pathToUtf8(archive));
    assert(reader);
    return reader.use_count() > 1;
}

// Runs the event loop for `ms`, whatever happens meanwhile.
void runEventsFor(int ms)
{
    waitUntil([] { return false; }, ms);
}

// The test takes a loaded track's extract away from under the player.
// Windows does not remove a file that is open, and the loaded player holds
// it, so there the player lets go of it first; elsewhere it stays loaded.
void takeExtractAway(seabass::gui::PlaybackController &player, const fs::path &extract)
{
#if defined(_WIN32)
    auto *media = player.findChild<QMediaPlayer *>();
    assert(media != nullptr && "the controller has its player once a track is loaded");
    media->setSource(QUrl());
    std::error_code ec;
    assert(waitUntil([&] { return fs::remove(extract, ec) || !fs::exists(extract); }));
#else
    (void)player;
    fs::remove(extract);
#endif
}

// Runs the event loop until no async worker is left running.
bool waitForNoWorkers(int timeoutMs = seabass::tests::HangLimitMs)
{
    return waitUntil([] { return seabass::gui::AsyncWorkers::instance().live() == 0; }, timeoutMs);
}

// Runs the event loop until some extract's partial file has grown past
// `minBytes`: the worker is mid-stream, not merely started, so a cancel
// now lands during the extract. With holdExtractsMidStreamForTesting(true)
// the worker is parked mid-stream anyway, so any size above zero is seen.
bool waitForPartialAbove(std::uintmax_t minBytes, int timeoutMs = seabass::tests::HangLimitMs)
{
    namespace paths = seabass::infrastructure::paths;
    return waitUntil([minBytes] {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator(paths::localExtractsDir(), ec)) {
            if (entry.path().extension() == ".part" && fs::file_size(entry.path(), ec) > minBytes) {
                return true;
            }
        }
        return false;
    }, timeoutMs);
}

template <typename Case>
void runCase(const char *name, Case run)
{
    run();
    std::cout << name << " OK" << std::endl;
}

}  // namespace

// The reader joins the library root and an entry with "/", and the test's
// cache / entry has the platform's separator: the same path.
bool sameFile(const std::string &read, const fs::path &expected)
{
    return fs::path(seabass::pathFromUtf8(read)).lexically_normal() == expected.lexically_normal();
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: browsed_backup_browse_test <anonymized_library dir> <alignment fixture dir>\n";
        return 2;
    }
    QCoreApplication app(argc, argv);

    const fs::path fixtureRoot = fs::path(argv[1]);
    const fs::path fixturePioneer = fixtureRoot / "rekordbox";
    assert(fs::exists(fixturePioneer / "rekordbox" / "export.pdb"));
    const fs::path audioFixture = fs::path(argv[2]) / "a-lead46-A.mp3";
    assert(fs::exists(audioFixture));
    const std::string audioBytes = readWholeFile(audioFixture);
    // A second fixture with a non-zero lead-in shift, as the base of the
    // big-tag entry below.
    const fs::path leadFixture = fs::path(argv[2]) / "a-lead21-D.mp3";
    assert(fs::exists(leadFixture));
    const std::string leadAudioBytes = readWholeFile(leadFixture);

    const fs::path scratch = seabass::testing::scratchRoot() / "browse-backup-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const fs::path browseCache = seabass::infrastructure::paths::localBrowsedBackupsDir();
    fs::create_directories(browseCache);
    const fs::path archivePath = scratch / "TOURSTICK.zip";

    // What the catalogs name, as entry names from the stick root: a
    // rekordbox track's audio and artwork, an Engine track's audio.
    std::string rbAudioEntry;
    std::string rbArtworkEntry;
    std::string rbSourceId;
    std::string enAudioEntry;
    std::string enSourceId;
    {
        KaitaiRekordboxReader rbReader(seabass::pathToUtf8(fixturePioneer));
        const auto rbTracks = rbReader.readAll();
        assert(!rbTracks.empty());
        rbSourceId = rbTracks.front().sourceId;
        rbAudioEntry = entryNameOf(rbTracks.front().filePath, fixtureRoot);
        rbArtworkEntry = entryNameOf(rbTracks.front().artworkPath, fixtureRoot);

        LibdjinteropEngineReader enReader(seabass::pathToUtf8(fixtureRoot / "engine"));
        const auto enTracks = enReader.readAll();
        assert(!enTracks.empty());
        for (const auto &track : enTracks) {
            if (!track.filePath.empty()) {
                enSourceId = track.sourceId;
                // The reader joins a row's path onto the Engine Library
                // folder itself, so the entry name keeps that prefix.
                enAudioEntry = "Engine Library/" + entryNameOf(track.filePath, fixtureRoot / "engine");
                break;
            }
        }
        assert(!enAudioEntry.empty());
        std::cout << "rekordbox track " << rbSourceId << " at " << rbAudioEntry << ", artwork " << rbArtworkEntry
                  << "; engine track " << enSourceId << " at " << enAudioEntry << "\n";
    }

    // A several-MB audio entry, to see the extract streamed out whole and
    // land the right size: deterministic bytes, so a wrong one shows.
    std::string bigBytes;
    bigBytes.reserve(5u << 20);
    for (std::size_t i = 0; i < (5u << 20); ++i) {
        bigBytes.push_back(static_cast<char>((i * 31 + 7) & 0xff));
    }
    // A several-MB entry that is also real audio, so a track loaded from
    // it plays once its extract has landed -- and big enough that the
    // extract is still running while the test looks at the player.
    const std::string bigPlayBytes = makeBigWavBytes(64u << 20);

    // A 229-byte Japanese file name: 75 characters, 3 bytes each in
    // UTF-8, plus ".wav". With the whole name in the extract's own file
    // name, that passes the 255-byte limit and the extract cannot be
    // created at all, so the track does not play.
    std::string longEntryName = "Contents/";
    for (int i = 0; i < 75; ++i) {
        longEntryName += "\xE3\x81\x82";  // あ
    }
    longEntryName += ".wav";
    assert(seabass::pathToUtf8(fs::path(seabass::pathFromUtf8(longEntryName)).filename()).size() == 229);

    // An MP3 with 1.5 MB of ID3v2 tags at its start (two tags, 600 KB and
    // 900 KB, as a big cover).
    const std::string bigTagBytes = makeId3v2Tag(600'000) + makeId3v2Tag(900'000) + leadAudioBytes;

    writeBackupOf(archivePath, fixtureRoot,
                  {{rbAudioEntry, audioBytes},
                   {rbArtworkEntry, makeImageBytes()},
                   {enAudioEntry, audioBytes},
                   {"Contents/big-mix.wav", bigBytes},
                   {"Contents/big-play.wav", bigPlayBytes},
                   {longEntryName, makeBigWavBytes(4u << 20)},
                   {"Contents/big-tag.mp3", bigTagBytes}});

    const fs::path cache = browseCache / "browse-backup-test";
    const auto opened = OpenStickBackup::execute(archivePath, cache);
    assert(opened.error.empty());
    assert(opened.libraryRoot == cache);
    assert(fs::exists(cache / "PIONEER" / "rekordbox" / "export.pdb"));
    assert(fs::exists(cache / "Engine Library" / "Database2" / "m.db"));
    // The audio and the artwork were deliberately not extracted: they are
    // only in the archive, which is the state this test exists for.
    assert(!fs::exists(cache / rbAudioEntry));
    assert(!fs::exists(cache / rbArtworkEntry));
    assert(!fs::exists(cache / enAudioEntry));
    assert(seabass::infrastructure::local::isBrowsedBackupRoot(cache));
    std::cout << "case 1 (backup opened, audio and artwork left in the archive) OK\n";

    // Read the libraries back out of the cache, as Browse does.
    const fs::path cachePioneer = cache / "PIONEER";
    const fs::path cacheEngine = cache / "Engine Library";
    std::string rbFilePath;
    std::string rbArtworkPath;
    std::string rbTitle;
    std::string rbArtist;
    {
        KaitaiRekordboxReader reader(seabass::pathToUtf8(cachePioneer));
        const auto tracks = reader.readAll();
        assert(!tracks.empty());
        const auto &track = tracks.front();
        assert(track.sourceId == rbSourceId);
        rbFilePath = track.filePath;
        rbArtworkPath = track.artworkPath;
        rbTitle = track.title;
        rbArtist = track.artist;
        assert(sameFile(rbFilePath, cache / rbAudioEntry));
        assert(sameFile(rbArtworkPath, cache / rbArtworkEntry));
        std::cout << "case 2 (libraries read from the cache, paths under it) OK\n";
    }
    std::string enFilePath;
    {
        LibdjinteropEngineReader reader(seabass::pathToUtf8(cacheEngine));
        const auto tracks = reader.readAll();
        assert(!tracks.empty());
        for (const auto &track : tracks) {
            if (track.sourceId == enSourceId) {
                enFilePath = track.filePath;
                break;
            }
        }
        assert(sameFile(enFilePath, cache / enAudioEntry));
    }

    // Cover art: the row's size and the detail pane's own size, both out of
    // the archive.
    {
        CoverCache covers(QString::fromStdString(seabass::pathToUtf8(scratch / "covers.db")));
        const QImage row = covers.cover(QString::fromStdString(rbArtworkPath), 40);
        assert(!row.isNull());
        assert(row.width() <= 40 && row.height() <= 40);
        const QImage detail = covers.cover(QString::fromStdString(rbArtworkPath), 0);
        assert(!detail.isNull());
        assert(detail.width() == 24 && detail.height() == 24);
        // A second ask is a cache hit, not a second archive read.
        const QImage again = covers.cover(QString::fromStdString(rbArtworkPath), 40);
        assert(!again.isNull());
        assert(covers.counters().memoryHits >= 1);
        std::cout << "case 3 (cover art from the archive, row and detail) OK\n";
    }

    // Playback of a rekordbox track: the audio is extracted off the GUI
    // thread into the app's on-disk extracts folder and played from there,
    // so the position advances. The artwork path the catalog named
    // survives load()'s on-disk check because the archive holds it, and
    // the track's preview waveform -- read through the archive's ANLZ --
    // arrives with it.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                    QString::fromStdString(rbSourceId), QString::fromStdString(rbFilePath),
                    QString::fromStdString(rbTitle), QString::fromStdString(rbArtist),
                    QString::fromStdString(rbArtworkPath), QVariantList{});
        assert(player.hasTrack());
        // The extract lands asynchronously: wait for it (or for the error).
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        assert(player.artworkPath() == QString::fromStdString(rbArtworkPath));
        assert(!player.extractingAudio());
        // It landed in the extracts folder under the app's data directory,
        // not in the system temp directory.
        assert(extractsInExtractsDir() == extractsBefore + 1);
        assert(extractsInTempDir() == 0);
        assert(seabass::infrastructure::paths::localExtractsDir().parent_path()
               == seabass::infrastructure::paths::localMetadataDir());
        assert(!player.waveform().isEmpty());

        QEventLoop loop;
        QTimer::singleShot(seabass::tests::HangLimitMs, &loop, &QEventLoop::quit);
        QObject::connect(&player, &PlaybackController::positionChanged, &loop, [&]() {
            if (player.position() > 0) {
                loop.quit();
            }
        });
        if (player.position() == 0) {
            loop.exec();
        }
        assert(player.position() > 0);
        assert(player.playing());
        std::cout << "case 4 (rekordbox track plays from the archive extract in the extracts folder, position "
                  << player.position() << " ms, waveform " << player.waveform().size() << " columns) OK\n";

        // Stopping removes the extract: nothing is left in the extracts
        // folder, and nothing was ever written into the archive.
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 5 (extract removed on stop) OK\n";
    }

    // The waveform popup's zoomed view on an Engine track: made from the
    // track's audio file, which here is the archive extract, so the popup
    // has data. Reopening it on the same track does not decode again: the
    // detail cache is keyed on the track's own path, not the extract's.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId), QString::fromStdString(enFilePath), QStringLiteral("engine track"),
                    QString(), QString(), QVariantList{});
        assert(player.hasTrack());
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());

        auto askPopup = [&]() {
            QEventLoop loop;
            QTimer::singleShot(seabass::tests::HangLimitMs, &loop, &QEventLoop::quit);
            QObject::connect(&player, &PlaybackController::detailWaveformChanged, &loop, [&]() {
                const QByteArray columns = player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
                if (!columns.isEmpty()) {
                    loop.quit();
                }
            });
            player.requestDetailWaveform();
            loop.exec();
            return player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
        };
        const QByteArray columns = askPopup();
        assert(!columns.isEmpty());
        std::cout << "case 6 (waveform popup has data decoded from the archive's audio: " << columns.size() / 3
                  << " columns) OK\n";
        // Reloading the same track extracts to a NEW file (the old extract
        // was removed on stop), but the popup on it does not decode again:
        // the detail cache is keyed on the track's own path, not the
        // extract's unique one.
        const int decodes = player.audioDetailDecodes();
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId), QString::fromStdString(enFilePath), QStringLiteral("engine track"),
                    QString(), QString(), QVariantList{});
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        const QByteArray again = askPopup();
        assert(!again.isEmpty());
        assert(player.audioDetailDecodes() == decodes);
        std::cout << "case 6b (the same track reloaded and reopened does not decode again) OK\n";
        player.stop();
    }

    // A missing entry is the usual "not available" state: an
    // audio path the archive does not hold loads as no track to play, not
    // as a hang.
    {
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                    QString::fromStdString(rbSourceId),
                    QString::fromStdString(seabass::pathToUtf8(cache / "Contents/nope.mp3")),
                    QStringLiteral("gone"), QStringLiteral("gone"), QString(), QVariantList{});
        assert(player.hasTrack());
        assert(!player.errorMessage().isEmpty());
        // A save is about to remove or move a file: the player lets go of
        // it, and only of that one (#271).
        const auto going = [](const std::filesystem::path &file) {
            std::thread([&file] {
                seabass::gui::StickEvents::instance().announceFileGoing(QString::fromStdString(seabass::pathToUtf8(file)));
            }).join();
            QCoreApplication::processEvents();
        };
        going(cache / "Contents/other.mp3");
        assert(player.hasTrack());
        going(cache / "Contents/nope.mp3");
        assert(!player.hasTrack());
        std::cout << "case 7 (missing archive entry reports not available) OK\n";
    }

    // A several-MB audio entry extracts whole and lands the right size, in
    // the extracts folder: streamed out of the archive in chunks, not read
    // into memory first.
    {
        const auto entry = seabass::infrastructure::local::browsedBackupEntryFor(cache / "Contents/big-mix.wav");
        assert(entry);
        assert(entry->size == bigBytes.size());
        const auto extracted = seabass::infrastructure::local::extractBrowsedBackupFile(*entry);
        assert(!extracted.damaged);
        const fs::path out = extracted.file;
        assert(out.parent_path() == seabass::infrastructure::paths::localExtractsDir());
        assert(fs::file_size(out) == bigBytes.size());
        assert(readWholeFile(out) == bigBytes);
        fs::remove(out);
        assert(extractsInTempDir() == 0);
        std::cout << "case 8 (a " << (bigBytes.size() >> 20) << " MB audio entry extracts whole, to the extracts folder) OK\n";
    }

    // The startup sweep: an extract whose owning process is gone is
    // removed, one whose owner is alive (this run's) is kept.
    {
        namespace sys = seabass::infrastructure::system;
        const fs::path dir = seabass::infrastructure::paths::localExtractsDir();
        fs::create_directories(dir);
        std::int64_t deadPid = 4000000;
        while (deadPid > 2 && sys::isProcessAlive(deadPid, 0)) {
            --deadPid;
        }
        assert(!sys::isProcessAlive(deadPid, 0));
        const std::string prefix = seabass::infrastructure::local::ExtractFilePrefix;
        const fs::path stale =
            dir / (prefix + std::to_string(deadPid) + "-1-0.mp3");
        const fs::path live =
            dir / (prefix + std::to_string(sys::currentPid()) + "-"
                    + std::to_string(sys::currentProcessStartId()) + "-0.mp3");
        { std::ofstream(stale, std::ios::binary) << "stale"; }
        { std::ofstream(live, std::ios::binary) << "live"; }
        seabass::infrastructure::local::removeStaleBrowsedBackupExtracts();
        assert(!fs::exists(stale));
        assert(fs::exists(live));
        fs::remove(live);
        std::cout << "case 9 (the startup sweep removes a dead run's extracts, keeps a live one's) OK\n";
    }

    // A cancelled extract leaves nothing behind (#226): stopping while a
    // several-MB entry is still being pulled out of the archive removes
    // the partial, and a completed extract does not outlive the cancel
    // either -- not even one that finished in the window before its
    // swallowed result. The extract is held mid-stream by a test hook, so
    // the cancel lands inside the running extract deterministically, not
    // whenever a 10 ms poll happens to catch the partial.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), false);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        // The worker parks mid-stream with the partial on disk.
        assert(waitForPartialAbove(0));
        player.stop();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitForNoWorkers());
        QCoreApplication::processEvents();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 10 (stop during the extract leaves nothing in the extracts folder) OK\n";
    }

    // The same when another track is loaded instead of stop(): the first
    // track's extract is dropped, only the new track's lands.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), false);
        assert(player.extractingAudio());
        assert(waitForPartialAbove(0));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("rb-track"),
                    QString::fromStdString(rbFilePath), QString::fromStdString(rbTitle),
                    QString::fromStdString(rbArtist), QString(), QVariantList{}, QString(), false);
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitForNoWorkers());
        QCoreApplication::processEvents();
        // Only the second track's extract may be there.
        assert(extractsInExtractsDir() == extractsBefore + 1);
        // On Windows the remove of an extract the player still holds open
        // fails and the path is kept for a retry; stop() comes through
        // dropExtractedAudioFile, which retries the pending removals, so
        // stopping again inside the wait runs the retry once the handle
        // release has landed. waitUntil runs the event loop, which is what
        // lets that release arrive. On POSIX the first stop() removes the
        // file at once, and the check right after it keeps that strict.
        player.stop();
#ifndef _WIN32
        assert(extractsInExtractsDir() == extractsBefore);
#endif
        assert(waitUntil([&] {
            player.stop();
            return extractsInExtractsDir() == extractsBefore;
        }));
        std::cout << "case 11 (loading another track during the extract drops the first one's) OK\n";
    }

    // The same when the controller goes away mid-extract.
    {
        const std::size_t extractsBefore = extractsInExtractsDir();
        {
            PlaybackController player;
            const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
            seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
            player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                        bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), false);
            assert(player.extractingAudio());
            assert(waitForPartialAbove(0));
        }
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitForNoWorkers());
        QCoreApplication::processEvents();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 12 (destroying the controller during the extract leaves nothing) OK\n";
    }

    // The old track must not play during an extract (#226): loadFile() a
    // file on disk and let it play, then load an archive-only track
    // paused and press play before the extract lands. The old file is
    // not playing then, and the extract is playing once it has landed.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        player.loadFile(QStringLiteral("rekordbox"), QString(), QString::fromStdString(seabass::pathToUtf8(audioFixture)),
                        QStringLiteral("disk track"), QStringLiteral("dj"));
        assert(waitUntil([&] { return player.playing() && player.position() > 0; }));
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), false);
        assert(player.extractingAudio());
        player.play();
        // No event loop has run since the play press, so the extract cannot
        // have landed; the old file must not be playing under the new title.
        assert(player.extractingAudio());
        assert(!player.playing());
        // And while the extract is still running, the old file never starts.
        const bool oldFilePlayedDuringExtract =
            waitUntil([&] { return player.playing() && player.extractingAudio(); }, 2000);
        assert(!oldFilePlayedDuringExtract);
        // The extract lands, and the remembered play press starts it.
        assert(waitUntil([&] {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        assert(waitUntil([&] { return player.playing() && player.position() > 0; }));
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 13 (a play press during the extract starts the extract, not the old file) OK\n";
    }

    // A pause() during an auto-play extract is not lost (#226): load()
    // with startPlaying=true and pause() before the extract lands -- the
    // track must land paused, not start on its own.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), true);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        // No event loop has run since the pause, so the extract cannot
        // have landed; the pause reaches the landing.
        player.pause();
        assert(waitUntil([&] {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        // A wrongly-kept auto-play would start within moments of landing.
        const bool startedAnyway = waitUntil([&] { return player.playing(); }, 3000);
        assert(!startedAnyway);
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 14 (a pause during an auto-play extract lands the track paused) OK\n";
    }

    // The same for togglePlay(): it flips the auto-play off while the
    // extract runs, so the track lands paused.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), true);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        player.togglePlay();
        assert(waitUntil([&] {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        const bool startedAnyway = waitUntil([&] { return player.playing(); }, 3000);
        assert(!startedAnyway);
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 15 (a togglePlay during an auto-play extract lands the track paused) OK\n";
    }

    // extractBrowsedBackupFile(entry, token, flight) itself (#226): a
    // flight whose cancelled flag is already set makes the completed
    // extract throw OperationCancelled at its last check
    // (browsed_backup_file.cpp), and nothing is left in the extracts
    // folder -- the token itself was never cancelled.
    {
        const auto entry = seabass::infrastructure::local::browsedBackupEntryFor(cache / rbAudioEntry);
        assert(entry);
        const std::size_t extractsBefore = extractsInExtractsDir();
        auto flight = std::make_shared<seabass::infrastructure::local::BrowsedBackupExtractFlight>();
        {
            std::lock_guard<std::mutex> lock(flight->mutex);
            flight->cancelled = true;
        }
        bool threw = false;
        try {
            seabass::infrastructure::local::extractBrowsedBackupFile(
                *entry, seabass::application::CancellationToken::none(), flight);
        } catch (const seabass::application::OperationCancelled &) {
            threw = true;
        }
        assert(threw);
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 16 (a pre-cancelled flight throws OperationCancelled and leaves nothing) OK\n";
    }

    // An extract that is finished, its result not delivered yet, when the
    // track is stopped: no event loop runs between load() and stop().
    runCase("case 17 (an extract finished just before stop() is removed)", [&] {
        PlaybackController player;
        const std::size_t before = extractsInExtractsDir();
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("finished"), QString::fromStdString(rbFilePath),
                    QStringLiteral("finished"), QString(), QString(), QVariantList{}, QString(), false);
        assert(seabass::gui::AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit) && "the extract ends");
        assert(player.extractingAudio());
        assert(extractsInExtractsDir() == before + 1);
        player.stop();
        assert(extractsInExtractsDir() == before);
    });

    // A seek during an extract is not reported as done (#226): seeked()
    // is forwarded as MPRIS's Seeked, and the seek has not happened, so
    // seek() emits nothing and jumpToHotCue() answers no while the
    // extract runs -- even for a hot cue the track carries.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString bigPath = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-play.wav"));
        const QVariantList cues{QVariantMap{{QStringLiteral("kind"), QStringLiteral("hot")},
                                            {QStringLiteral("hotCueNumber"), 1},
                                            {QStringLiteral("positionMs"), 5000.0}}};
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    bigPath, QStringLiteral("big play"), QString(), QString(), cues, QString(), false);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        // No event loop has run since the load, so the extract cannot
        // have landed; the seek and the jump land during it.
        int seekedCount = 0;
        QObject::connect(&player, &PlaybackController::seeked, &player, [&] { ++seekedCount; });
        player.seek(12345);
        assert(seekedCount == 0);
        assert(!player.jumpToHotCue(1));
        assert(seekedCount == 0);
        player.stop();
        assert(waitForNoWorkers());
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 18 (a seek during the extract is not reported as seeked; jumpToHotCue says no) OK\n";
    }

    // The popup opened during an extract gets the audio detail once the
    // extract lands (#226). The extract is held mid-stream, so the first,
    // audio-less answer is in before it can land.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId), QString::fromStdString(enFilePath), QStringLiteral("engine track"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        assert(waitForPartialAbove(0));
        // The popup opens while the extract is held mid-stream: no audio
        // file yet, so the first answer has no columns and decoded nothing.
        QEventLoop loop;
        QTimer::singleShot(seabass::tests::HangLimitMs, &loop, &QEventLoop::quit);
        QObject::connect(&player, &PlaybackController::detailWaveformChanged, &loop, &QEventLoop::quit);
        player.requestDetailWaveform();
        loop.exec();
        assert(player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty());
        const int decodesBefore = player.audioDetailDecodes();
        assert(decodesBefore == 0);
        // The extract lands: the ask must go again, now with the audio file.
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        assert(waitUntil([&]() {
            return !player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty();
        }));
        assert(player.audioDetailDecodes() == decodesBefore + 1);
        const QByteArray landed = player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 19 (the popup opened during the extract gets the audio detail when it lands: "
                  << landed.size() / 3 << " columns) OK\n";
    }

    // A 229-byte non-ASCII name in the archive still plays (#226): the
    // extract's file name keeps only the short ASCII extension, so the
    // name on disk stays under the 255-byte file name limit -- with the
    // whole original name it passed 255 bytes and the extract could not
    // be created at all, so the track reported "audio file not found".
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        const QString longPath =
            QString::fromStdString(seabass::pathToUtf8(cache / seabass::pathFromUtf8(longEntryName)));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("long-name"),
                    longPath, QStringLiteral("long name"), QString(), QString(), QVariantList{}, QString(), true);
        assert(player.hasTrack());
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        // The extract landed under a name that fits: short, and still
        // carrying the extension so the decoder recognises the file.
        const auto files = extractFiles();
        assert(files.size() == extractsBefore + 1);
        const std::string outName = seabass::pathToUtf8(files.back().filename());
        assert(outName.size() <= 255);
        assert(outName.size() > std::string(seabass::infrastructure::local::ExtractFilePrefix).size());
        assert(outName.size() >= 4 && outName.compare(outName.size() - 4, 4, ".wav") == 0);
        // And the track plays from it.
        assert(waitUntil([&]() { return player.playing() && player.position() > 0; }));
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 20 (a 229-byte Japanese name plays: the extract's name keeps only the extension, "
                  << outName.size() << " bytes) OK\n";
    }

    // The normal way the popup opens, not held mid-extract: load, sleep
    // on the GUI thread without running events (so the extract's result
    // -- however finished its worker is -- has not been delivered), ask,
    // then run the event loop. The first, audio-less detail request is
    // still outstanding when the extract lands; both asks use the track
    // serial as their key, so startOnSticks() would let the running one
    // serve the new one, whose worker captured the empty audio path. The
    // landing must cancel it and ask again with the audio file.
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId), QString::fromStdString(enFilePath), QStringLiteral("engine track"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        // No events are processed during the sleep, so the extract's
        // result cannot have been delivered however fast its worker was.
        QThread::msleep(300);
        assert(player.extractingAudio());
        player.requestDetailWaveform();
        // Now the event loop runs: the extract lands while the first,
        // audio-less detail request is still outstanding.
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        assert(waitUntil([&]() {
            return !player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty();
        }));
        assert(player.audioDetailDecodes() == 1);
        const QByteArray columns = player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 21 (the popup opened normally gets the audio detail when the extract lands: "
                  << columns.size() / 3 << " columns, 1 decode) OK\n";
    }

    // The popup closed during the extract and opened again after it
    // landed: the landing must forget the audio-less answer even when
    // nothing is wanted at that moment, or the reopened popup is served
    // the audio-less answer forever (the ask returns early because
    // m_detailSerial is still this track's).
    {
        PlaybackController player;
        const std::size_t extractsBefore = extractsInExtractsDir();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId), QString::fromStdString(enFilePath), QStringLiteral("engine track"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.hasTrack());
        assert(player.extractingAudio());
        assert(waitForPartialAbove(0));
        // The popup opens while the extract is held: the first answer is
        // audio-less.
        QEventLoop loop;
        QTimer::singleShot(seabass::tests::HangLimitMs, &loop, &QEventLoop::quit);
        QObject::connect(&player, &PlaybackController::detailWaveformChanged, &loop, &QEventLoop::quit);
        player.requestDetailWaveform();
        loop.exec();
        assert(player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty());
        assert(player.audioDetailDecodes() == 0);
        // The popup closes during the extract, then the extract lands.
        player.releaseDetailWaveform();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractsInExtractsDir() == extractsBefore + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        // The popup opens again, now that the audio file is there.
        player.requestDetailWaveform();
        assert(waitUntil([&]() {
            return !player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty();
        }));
        assert(player.audioDetailDecodes() == 1);
        const QByteArray columns = player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
        player.stop();
        assert(extractsInExtractsDir() == extractsBefore);
        std::cout << "case 22 (the popup reopened after the extract landed gets the audio detail: "
                  << columns.size() / 3 << " columns, 1 decode) OK\n";
    }

    // An archive-only MP3 with 1.5 MB of ID3v2 tags at its start: the cue
    // is where the sound is as soon as load() returns, the extract held.
    runCase("case 23 (an archive MP3 with 1.5 MB of tags has its cue shifted at once)", [&] {
        namespace audio = seabass::infrastructure::audio;
        const double shift =
            audio::playbackShiftFor(seabass::pathToUtf8(leadFixture), audio::GridTimeline::Engine).cuesMs;
        assert(shift != 0.0);
        PlaybackController player;
        const QVariantList cues{QVariantMap{{QStringLiteral("positionMs"), 5000.0}}};
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("engine"), QString::fromStdString(seabass::pathToUtf8(cacheEngine)),
                    QString::fromStdString(enSourceId),
                    QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-tag.mp3")),
                    QStringLiteral("big tag"), QString(), QString(), cues, QString(), false);
        const double at = player.cues().first().toMap().value(QStringLiteral("positionMs")).toDouble();
        const bool extracting = player.extractingAudio();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(extracting);
        assert(std::abs(at - (5000.0 + shift)) < 0.001);
    });

    // Loaded after another MP3, the extract tells of itself before this
    // track's own shift is worked out: a place for a cue is not known then,
    // neither by the last track's shift nor by none (#102).
    runCase("case 23b (no place for a cue until the track's own shift is in)", [&] {
        namespace audio = seabass::infrastructure::audio;
        const double shift =
            audio::playbackShiftFor(seabass::pathToUtf8(leadFixture), audio::GridTimeline::Rekordbox).cuesMs;
        assert(shift != 0.0);
        const auto load = [](PlaybackController &player, const fs::path &file) {
            player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("lead"),
                        QString::fromStdString(seabass::pathToUtf8(file)), QStringLiteral("lead"), QString(), QString(),
                        QVariantList{}, QString(), false);
        };
        const fs::path onDisk = scratch / "lead.mp3";
        fs::copy_file(leadFixture, onDisk, fs::copy_options::overwrite_existing);
        std::vector<QVariant> told;
        PlaybackController player;
        load(player, onDisk);
        assert(player.cuePositionAt(5000.0) == QVariant(std::round(5000.0 - shift)) && "the track on disk");
        QObject::connect(&player, &PlaybackController::extractingAudioChanged, &player,
                         [&] { told.push_back(player.cuePositionAt(5000.0)); });
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        load(player, cache / "Contents/big-tag.mp3");
        const std::vector<QVariant> whileLoading = told;
        const QVariant loaded = player.cuePositionAt(5000.0);
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(whileLoading.size() == 1 && "told of the extract once, during load()");
        assert(!whileLoading.front().isValid() && "not known during load()");
        assert(loaded == QVariant(std::round(5000.0 - shift)) && "known once load() returns");
    });

    // A removal that fails is retried, not left until the next start
    // (#226): on Windows the popup's decoder may still hold the extract
    // open when the track changes, so the remove fails. Forced here
    // without chmod: a non-empty folder at the extract's path. The failed
    // path is kept and tried again at the next track change.
    {
        PlaybackController player;
        const auto before = extractFiles();
        player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                    QString::fromStdString(rbSourceId), QString::fromStdString(rbFilePath),
                    QString::fromStdString(rbTitle), QString::fromStdString(rbArtist),
                    QString(), QVariantList{}, QString(), false);
        assert(player.hasTrack());
        assert(waitUntil([&]() {
            return (!player.extractingAudio() && extractFiles().size() == before.size() + 1)
                || !player.errorMessage().isEmpty();
        }));
        assert(player.errorMessage().isEmpty());
        fs::path extract;
        for (const auto &file : extractFiles()) {
            bool known = false;
            for (const auto &old : before) {
                if (old == file) {
                    known = true;
                }
            }
            if (!known) {
                extract = file;
            }
        }
        assert(!extract.empty());
        assert(fs::is_regular_file(extract));
        // The test takes the extract file away and puts a non-empty folder
        // at its path: a remove of it now fails.
        takeExtractAway(player, extract);
        fs::create_directories(extract / "occupied");
        // A track change tries to remove it, fails, and keeps the path.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("big-play"),
                    QString::fromStdString(seabass::pathToUtf8(cache / seabass::pathFromUtf8("Contents/big-play.wav"))),
                    QStringLiteral("big play"), QString(), QString(), QVariantList{}, QString(), false);
        assert(player.extractRemovalsPending() == 1);
        assert(fs::is_directory(extract));
        // The obstacle's content goes, the folder itself stays, so the
        // retry can remove it now.
        fs::remove(extract / "occupied");
        // The next track change retries the removal and succeeds.
        player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                    QString::fromStdString(rbSourceId), QString::fromStdString(rbFilePath),
                    QString::fromStdString(rbTitle), QString::fromStdString(rbArtist),
                    QString(), QVariantList{}, QString(), false);
        assert(player.extractRemovalsPending() == 0);
        assert(!fs::exists(extract));
        assert(waitUntil([&]() {
            return !player.extractingAudio() || !player.errorMessage().isEmpty();
        }));
        player.stop();
        std::cout << "case 24 (a failed extract removal is retried at the next track change) OK\n";
    }

    // The same at quit: the destructor retries what is still pending.
    {
        fs::path extract;
        {
            PlaybackController player;
            const auto before = extractFiles();
            player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                        QString::fromStdString(rbSourceId), QString::fromStdString(rbFilePath),
                        QString::fromStdString(rbTitle), QString::fromStdString(rbArtist),
                        QString(), QVariantList{}, QString(), false);
            assert(player.hasTrack());
            assert(waitUntil([&]() {
                return (!player.extractingAudio() && extractFiles().size() == before.size() + 1)
                    || !player.errorMessage().isEmpty();
            }));
            assert(player.errorMessage().isEmpty());
            for (const auto &file : extractFiles()) {
                bool known = false;
                for (const auto &old : before) {
                    if (old == file) {
                        known = true;
                    }
                }
                if (!known) {
                    extract = file;
                }
            }
            assert(!extract.empty());
            takeExtractAway(player, extract);
            fs::create_directories(extract / "occupied");
            player.stop();
            assert(player.extractRemovalsPending() == 1);
            assert(fs::is_directory(extract));
            // The obstacle's content goes before the controller goes away.
            fs::remove(extract / "occupied");
        }
        assert(!fs::exists(extract));
        std::cout << "case 25 (a failed extract removal is retried at quit) OK\n";
    }

    // One library on a stick and in a backup of it: the same cue from the
    // reader, in the player and in the detail pane, whichever lead-in
    // source the read goes through (the reader's own, and the ones the
    // catalog cache's Tracks and Cues stages use).
    runCase("case 26 (an Engine MP3's cue is the same on a stick and in its backup)", [&] {
        namespace local = seabass::infrastructure::local;
        const fs::path stick = scratch / "cue-stick";
        fs::create_directories(stick);
        fs::copy(fixtureRoot / "engine", stick / "Engine Library", fs::copy_options::recursive);
        std::string cuedId;
        fs::path audio;
        {
            LibdjinteropEngineReader reader(seabass::pathToUtf8(stick / "Engine Library"));
            for (const auto &track : reader.readAll()) {
                if (track.filePath.ends_with(".mp3") && !track.cues.empty()) {
                    cuedId = track.sourceId;
                    audio = seabass::pathFromUtf8(track.filePath);
                    break;
                }
            }
        }
        assert(!cuedId.empty());
        fs::create_directories(audio.parent_path());
        std::ofstream(audio, std::ios::binary) << leadAudioBytes;
        const fs::path archive = scratch / "cue-stick.zip";
        writeBackupOf(archive, fixtureRoot,
                      {{seabass::pathToGenericUtf8(fs::relative(audio, stick)), leadAudioBytes}});
        const fs::path opened = browseCache / "cue-stick";
        assert(OpenStickBackup::execute(archive, opened).error.empty());

        struct CueAt
        {
            double reader, player, detailPane;
        };
        const auto cueAt = [&](const fs::path &root, int source) {
            seabass::application::NullTrackMetadataProbe noProbe;
            local::CachedSampleRates rates(seabass::pathToUtf8(root), noProbe);
            LibdjinteropEngineReader reader(seabass::pathToUtf8(root / "Engine Library"));
            if (source == 1) {
                reader.setLeadInSource([&](const std::string &file) { return rates.leadInByPathOf(file); });
            } else if (source == 2) {
                reader.setLeadInSource([&](const std::string &file) { return rates.leadInOf(file); });
            }
            for (const auto &track : reader.readAll()) {
                if (track.sourceId != cuedId) {
                    continue;
                }
                const auto positionOf = [](const QVariantList &cues) {
                    return cues.first().toMap().value(QStringLiteral("positionMs")).toDouble();
                };
                CueAt at{track.cues.front().positionMs, 0, 0};
                const QVariantList cues{QVariantMap{{QStringLiteral("positionMs"), at.reader}}};
                const QString file = QString::fromStdString(track.filePath);
                PlaybackController player;
                at.detailPane = positionOf(player.cuesOnGridTimeline(QStringLiteral("engine"), file, cues));
                player.load(QStringLiteral("engine"), QString(), QStringLiteral("cued"), file, QStringLiteral("cued"),
                            QString(), QString(), cues, QString(), false);
                at.player = positionOf(player.cues());
                return at;
            }
            assert(false);
            return CueAt{};
        };
        for (const int source : {0, 1, 2}) {
            const CueAt onStick = cueAt(stick, source);
            const CueAt inBackup = cueAt(opened, source);
            std::cout << "  source " << source << ": stick " << onStick.reader << " / " << onStick.player << " / "
                      << onStick.detailPane << ", backup " << inBackup.reader << " / " << inBackup.player << " / "
                      << inBackup.detailPane << "\n";
            assert(std::abs(onStick.reader - onStick.player) > 1.0);  // a file with a shift to get wrong
            assert(std::abs(inBackup.reader - onStick.reader) < 0.001);
            assert(std::abs(inBackup.player - onStick.player) < 0.001);
            assert(std::abs(inBackup.detailPane - onStick.detailPane) < 0.001);
        }
    });

    // Entries whose local header is overwritten ("not available"), one
    // with a changed byte in its audio (unpacks whole, CRC fails: played
    // with a warning), one whose deflated data is cut short in the central
    // directory (unpacks as far as it goes: played with a warning), one
    // cut to almost nothing (nothing readable: refused), and one of only
    // zero bytes with a wrong CRC (unpacks whole, fails the CRC, but the
    // player finds nothing playable in it: refused).
    const fs::path damagedArchive = scratch / "damaged.zip";
    // An MP3 of ID3 tags plus zeros, like a real one with a big cover but
    // no audio behind it: loads with length 0 and no error of its own.
    const std::string taggedZerosBytes = makeId3v2Tag(600'000) + makeId3v2Tag(900'000) + std::string(1'000'000, '\0');
    // A playable FLAC whose STREAMINFO states no total_samples, as a
    // piped encoder writes it: Qt's FFmpeg player loads it with a length
    // of 0 and no error, as it does the zeros, but it plays (#226).
    std::string noLengthFlacBytes = readWholeFile(fs::path(argv[2]) / "k-ref.flac");
    {
        // "fLaC", the STREAMINFO block's 4-byte header, then its data:
        // total_samples is the low 4 bits of data byte 13 and bytes 14-17.
        assert(noLengthFlacBytes.compare(0, 4, "fLaC") == 0 && (noLengthFlacBytes[4] & 0x7f) == 0);
        noLengthFlacBytes[8 + 13] = static_cast<char>(noLengthFlacBytes[8 + 13] & 0xf0);
        for (int i = 14; i <= 17; ++i) {
            noLengthFlacBytes[static_cast<std::size_t>(8 + i)] = '\0';
        }
    }
    writeBackupOf(damagedArchive, fixtureRoot,
                  {{"Contents/header.mp3", leadAudioBytes},
                   {"Contents/cover.jpg", makeImageBytes()},
                   {"Contents/bytes.mp3", leadAudioBytes},
                   {"Contents/zeros.mp3", std::string(4096, '\0')},
                   {"Contents/tagged-zeros.mp3", taggedZerosBytes},
                   {"Contents/zeros.flac", std::string(1'000'000, '\0')},
                   {"Contents/no-length.flac", noLengthFlacBytes}},
                  {{"Contents/truncated.mp3", leadAudioBytes},
                   {"Contents/unreadable.mp3", leadAudioBytes}});
    // Where the changed byte sits, and the zeros entry's CRC as written
    // (case 39 repairs the byte, case 42 the CRC, each restoring the
    // archive's timestamp, so the repaired entry reads under the same
    // cache key as the damaged one).
    std::uint64_t bytesFlipAt = 0;
    std::uint32_t zerosCrc = 0;
    {
        std::map<std::string, std::uint64_t> at;
        std::uint64_t truncatedCompressed = 0;
        {
            const PosixArchiveFile file(damagedArchive, PosixArchiveFile::OpenMode::ReadOnly);
            const Zip64Reader reader = Zip64Reader::open(file);
            for (const char *name : {"Contents/header.mp3", "Contents/cover.jpg"}) {
                at[name] = reader.entries()[*reader.findEntry(name)].localHeaderOffset;
            }
            // The last byte of the audio, not the middle of it: a changed
            // byte there cannot keep the decoder from playing the track.
            at["bytes"] = reader.dataOffset(*reader.findEntry("Contents/bytes.mp3")) + leadAudioBytes.size() - 1;
            truncatedCompressed = reader.entries()[*reader.findEntry("Contents/truncated.mp3")].compressedSize;
            zerosCrc = reader.entries()[*reader.findEntry("Contents/zeros.mp3")].crc32;
        }
        std::fstream file(damagedArchive, std::ios::binary | std::ios::in | std::ios::out);
        for (const auto &[name, offset] : at) {
            file.seekg(static_cast<std::streamoff>(offset));
            const char was = static_cast<char>(file.get());
            file.seekp(static_cast<std::streamoff>(offset));
            file.put(static_cast<char>(~was));
        }
        file.close();
        bytesFlipAt = at["bytes"];
        // The truncated entry: the central directory claims 60% of its
        // deflated data, so unpacking stops there, after the bytes before.
        patchCentralCompressedSize(damagedArchive, "Contents/truncated.mp3",
                                   static_cast<std::uint32_t>(truncatedCompressed * 3 / 5));
        // The unreadable one: two bytes of deflate unpack to nothing at all.
        patchCentralCompressedSize(damagedArchive, "Contents/unreadable.mp3", 2);
        // The zeros entry: unpacks whole but fails the CRC check.
        patchCentralCrc(damagedArchive, "Contents/zeros.mp3", 0xdeadbeefu);
        // The tagged zeros: same, and the player loads them with length 0
        // and no error of its own.
        patchCentralCrc(damagedArchive, "Contents/tagged-zeros.mp3", 0xdeadbeefu);
        // Zeros as .flac, and the FLAC without a length: same.
        patchCentralCrc(damagedArchive, "Contents/zeros.flac", 0xdeadbeefu);
        patchCentralCrc(damagedArchive, "Contents/no-length.flac", 0xdeadbeefu);
    }
    // The archive's timestamp after the last patch above, not before it:
    // the cache key counts whole seconds, and the cases that repair an
    // entry restore this time, which must be the one the damaged read saw
    // -- read before the patches, a later second makes the restored key
    // differ from the damaged one's and the case passes without its fix.
    const fs::file_time_type damagedArchiveMtime = seabass::infrastructure::lastWriteTime(damagedArchive);
    const fs::path damaged = browseCache / "damaged";
    assert(OpenStickBackup::execute(damagedArchive, damaged).error.empty());
    const auto damagedPath = [&](const char *name) {
        return QString::fromStdString(seabass::pathToUtf8(damaged / name));
    };
    const QString notInBackup =
        QStringLiteral("This track's audio is not in the backup, or the backup cannot be read.");
    runCase("case 27 (a damaged header: audio and cover not available)", [&] {
        const QString file = damagedPath("Contents/header.mp3");
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("damaged"), file, QStringLiteral("damaged"),
                    QString(), damagedPath("Contents/cover.jpg"), QVariantList{}, QString(), false);
        assert(player.errorMessage() == notInBackup);
        assert(player.artworkPath().isEmpty());
        player.loadFile(QStringLiteral("rekordbox"), QString(), file, QStringLiteral("damaged"), QString());
        assert(player.errorMessage() == notInBackup);
        assert(player.positionOnCueTimeline(QStringLiteral("engine"), file, 5000.0) == 5000.0);
        CoverCache covers(QString::fromStdString(seabass::pathToUtf8(scratch / "damaged-covers.db")));
        assert(covers.cover(damagedPath("Contents/cover.jpg"), 40).isNull());
    });

    // Loads an entry that cannot be extracted and gives the message shown.
    const auto extractError = [&](const QString &file) {
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("failing"), file, QStringLiteral("failing"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }) && "the extract ends");
        std::cout << "  \"" << player.errorMessage().toStdString() << "\"\n";
        return player.errorMessage();
    };
    // An entry with a changed byte unpacks to its full length but fails
    // the CRC check: it plays, with a warning, and the extract is removed
    // like any other (#226 follow-up). The next good track carries no
    // warning, and the same damaged track played again warns again.
    runCase("case 28 (an entry with changed bytes plays, with a warning)", [&] {
        const QString file = damagedPath("Contents/bytes.mp3");
        const auto beforeFiles = extractFiles();
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("damaged"), file, QStringLiteral("damaged"),
                    QString(), QString(), QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().isEmpty());
        assert(player.damagedInBackup());
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(player.playing());
        // The extract is the entry's full length: unpacked whole, only the
        // CRC failed. It stays while the track is loaded.
        assert(extractsInExtractsDir() == before + 1);
        assert(fs::file_size(newExtractSince(beforeFiles)) == leadAudioBytes.size());
        // The next good track: no warning.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("good"),
                    QString::fromStdString(rbFilePath), QStringLiteral("good"), QString(), QString(), QVariantList{});
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().isEmpty());
        assert(!player.damagedInBackup());
        assert(waitUntil([&] { return player.position() > 0; }));
        // The same damaged track again: the warning comes again.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("damaged"), file, QStringLiteral("damaged"),
                    QString(), QString(), QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.damagedInBackup());
        assert(player.errorMessage().isEmpty());
        assert(waitUntil([&] { return player.position() > 0; }));
        // Stopped: the warning goes, and the damaged extract with it.
        player.stop();
        assert(!player.damagedInBackup());
        assert(extractsInExtractsDir() == before);
    });
    // An entry whose deflated data is cut short unpacks as far as it goes,
    // with at least some audio: it plays, with the same warning.
    runCase("case 28b (a truncated entry plays as far as it goes, with a warning)", [&] {
        const QString file = damagedPath("Contents/truncated.mp3");
        const auto beforeFiles = extractFiles();
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("truncated"), file,
                    QStringLiteral("truncated"), QString(), QString(), QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().isEmpty());
        assert(player.damagedInBackup());
        assert(waitUntil([&] { return player.position() > 0; }));
        // The extract holds what unpacked: some audio, not all of it.
        assert(extractsInExtractsDir() == before + 1);
        const std::uintmax_t extractSize = fs::file_size(newExtractSince(beforeFiles));
        assert(extractSize > 0 && extractSize < leadAudioBytes.size());
        player.stop();
        assert(!player.damagedInBackup());
        assert(extractsInExtractsDir() == before);
    });
    // An entry that unpacks to nothing at all is refused, with the message
    // it has now and no warning.
    runCase("case 28c (an entry with nothing readable is refused, no warning)", [&] {
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("unreadable"),
                    damagedPath("Contents/unreadable.mp3"), QStringLiteral("unreadable"), QString(), QString(),
                    QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().contains(QStringLiteral("damaged")));
        assert(!player.damagedInBackup());
        assert(!player.playing());
        assert(extractsInExtractsDir() == before);
    });
    runCase("case 29 (no room for the extract, and no folder for it: the message says so)", [&] {
        namespace backup = seabass::infrastructure::backup;
        const QString file = QString::fromStdString(rbFilePath);
        const std::size_t before = extractsInExtractsDir();
        backup::spaceMeterForTesting() = [](const fs::path &, std::error_code &) {
            backup::SpaceFigures figures;
            figures.filesystemBytes = 1u << 20;
            return std::optional<backup::SpaceFigures>(figures);
        };
        const QString full = extractError(file);
        backup::spaceMeterForTesting() = nullptr;
        assert(full.contains(QStringLiteral("not enough free space")) && full.contains(QStringLiteral("1 MB free")));
        assert(extractsInExtractsDir() == before);

        const fs::path folder = seabass::infrastructure::paths::localExtractsDir();
        const fs::path aside = folder.parent_path() / "extracts-aside";  // a rename, so on one mount
        fs::rename(folder, aside);
        std::ofstream(folder) << "in the way";
        const QString blocked = extractError(file);
        fs::remove(folder);
        fs::rename(aside, folder);
        assert(blocked.contains(QStringLiteral("could not")) && !blocked.contains(QStringLiteral("not found")));
    });

    // A rekordbox track's popup, opened during the extract, of an MP3 with
    // 1.5 MB of tags: its waveform starts where the grid does, and the
    // landing extract does not have it read again.
    runCase("case 30 (a rekordbox popup opened during the extract: on its grid, read once)", [&] {
        namespace audio = seabass::infrastructure::audio;
        const double shift =
            audio::playbackShiftFor(seabass::pathToUtf8(leadFixture), audio::GridTimeline::Rekordbox).beatsMs;
        assert(shift != 0.0);
        PlaybackController player;
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString::fromStdString(seabass::pathToUtf8(cachePioneer)),
                    QString::fromStdString(rbSourceId),
                    QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-tag.mp3")),
                    QStringLiteral("big tag"), QString(), QString(), QVariantList{}, QString(), false);
        assert(waitForPartialAbove(0));
        int answers = 0;
        QObject::connect(&player, &PlaybackController::detailWaveformChanged, &player, [&] { ++answers; });
        player.requestDetailWaveform();
        assert(waitUntil([&] { return answers == 1; }));
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().isEmpty());
        assert(waitForNoWorkers());
        waitUntil([&] { return answers > 1; }, 500);
        assert(answers == 1);
        assert(std::abs(player.detailWaveform().value(QStringLiteral("startMs")).toDouble() - shift) < 0.001);
    });

    // The play key shows Pause from load() on, without a gap at the landing.
    runCase("case 30b (the play key shows Pause from load() until the track plays)", [&] {
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("key"), QString::fromStdString(rbFilePath),
                    QStringLiteral("key"), QString(), QString(), QVariantList{});
        assert(player.playWhenExtracted() && !player.playing());
        bool gap = false;
        const auto look = [&] { gap = gap || (!player.playing() && !player.playWhenExtracted()); };
        QObject::connect(&player, &PlaybackController::playingChanged, &player, look);
        QObject::connect(&player, &PlaybackController::playWhenExtractedChanged, &player, look);
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(player.playing() && !player.playWhenExtracted());
        assert(!gap);

        // Pressed when the extract has landed and the file is still loading.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("key"), QString::fromStdString(rbFilePath),
                    QStringLiteral("key"), QString(), QString(), QVariantList{});
        bool pressed = false;
        QObject::connect(&player, &PlaybackController::durationSerialChanged, &player, [&] {
            if (!pressed && !player.playing() && player.playWhenExtracted()) {
                pressed = true;
                player.togglePlay();
            }
        });
        assert(waitUntil([&] { return pressed; }));
        assert(!waitUntil([&] { return player.playing(); }, 1000));
        assert(!player.playWhenExtracted());
    });

    // The other library's side picked while the extract runs, and again
    // once it has landed (#397): one extract, which plays on.
    runCase("case 30c (a side switch keeps the extract, under way or landed)", [&] {
        const QString file = QString::fromStdString(seabass::pathToUtf8(cache / "Contents/big-tag.mp3"));
        const auto switchTo = [&](PlaybackController &player, const QString &format) {
            return player.switchSide(format, QString(), QStringLiteral("side"), file, format, QString(), QString(),
                                     QVariantList{});
        };
        const auto before = extractFiles();
        PlaybackController player;
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("side"), file, QStringLiteral("rekordbox"),
                    QString(), QString(), QVariantList{});
        assert(waitForPartialAbove(0));
        const bool switched = switchTo(player, QStringLiteral("engine"));
        const bool goesOn = player.extractingAudio() && player.playWhenExtracted();
        seabass::infrastructure::local::holdExtractsMidStreamForTesting(false);
        assert(switched && goesOn);
        assert(waitUntil([&] { return player.playing() && player.position() > 0; }));
        assert(player.currentFormat() == QStringLiteral("engine"));
        assert(player.durationSerial() == player.trackSerial());
        const fs::path extract = newExtractSince(before);
        assert(!extract.empty());
        int stops = 0;
        QObject::connect(&player, &PlaybackController::playingChanged, &player, [&] { ++stops; });
        const qint64 at = player.position();
        assert(switchTo(player, QStringLiteral("rekordbox")));
        assert(!player.extractingAudio() && player.playing() && player.position() >= at);
        assert(stops == 0 && newExtractSince(before) == extract);
    });
    runCase("case 31 (a backup whose archive is gone says so)", [&] {
        const fs::path moved = scratch / "damaged-moved.zip";
        fs::rename(damagedArchive, moved);
        assert(extractError(damagedPath("Contents/bytes.mp3")) == notInBackup);
        fs::rename(moved, damagedArchive);
    });

#ifdef Q_OS_LINUX
    // What the desktop's media applet is told of a browsed backup's track:
    // the extract's wish as its status, and no art URL that names no file.
    runCase("case 32 (MPRIS: playing while the extract will play, no art URL from the archive)", [&] {
        const auto loadWith = [&](PlaybackController &player, const QString &artwork) {
            player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("mpris"),
                        QString::fromStdString(rbFilePath), QStringLiteral("mpris"), QString(), artwork, QVariantList{});
        };
        const fs::path onDisk = scratch / "on-disk.png";
        std::ofstream(onDisk, std::ios::binary) << makeImageBytes();
        QObject host;
        PlaybackController player;
        const seabass::gui::MprisPlayerAdaptor mpris(&host, &player);
        loadWith(player, QString::fromStdString(rbArtworkPath));
        assert(!player.artworkPath().isEmpty());
        assert(!mpris.metadata().contains(QStringLiteral("mpris:artUrl")));
        assert(mpris.playbackStatus() == QStringLiteral("Playing"));
        player.togglePlay();
        assert(mpris.playbackStatus() == QStringLiteral("Paused"));
        loadWith(player, QString::fromStdString(seabass::pathToUtf8(onDisk)));
        assert(mpris.metadata().contains(QStringLiteral("mpris:artUrl")));
    });
#endif

    // An entry that claims 1 byte but unpacks to a whole audio file: the
    // extract never grows past the claimed length, however much the
    // stream holds (a 200 MB extract past the free-space check is the bug
    // this stops), and the wrong length counts as damage.
    runCase("case 33 (an entry unpacking past its claimed length stops at it)", [&] {
        namespace local = seabass::infrastructure::local;
        const fs::path lyingArchive = scratch / "lying.zip";
        writeBackupOf(lyingArchive, fixtureRoot, {}, {{"Contents/lying.mp3", leadAudioBytes}});
        patchCentralUncompressedSize(lyingArchive, "Contents/lying.mp3", 1);
        const fs::path lying = browseCache / "lying";
        assert(OpenStickBackup::execute(lyingArchive, lying).error.empty());
        const auto entry = local::browsedBackupEntryFor(lying / "Contents/lying.mp3");
        assert(entry && entry->size == 1);
        const auto extracted = local::extractBrowsedBackupFile(*entry);
        assert(extracted.damaged);
        assert(fs::file_size(extracted.file) == 1);
        fs::remove(extracted.file);
    });

    // A read error in the middle of an entry (the backup's drive unplugged
    // while it unpacks) is not damage: the track is refused with the
    // message it had before a damaged entry was played, and no part of
    // the extract is left.
    runCase("case 34 (a read error mid-entry refuses the track, no file left)", [&] {
        namespace local = seabass::infrastructure::local;
        const fs::path ioArchive = scratch / "io-error.zip";
        writeBackupOf(ioArchive, fixtureRoot, {{"Contents/big.wav", bigBytes}});
        const fs::path ioCache = browseCache / "io-error";
        assert(OpenStickBackup::execute(ioArchive, ioCache).error.empty());
        const QString file = QString::fromStdString(seabass::pathToUtf8(ioCache / "Contents/big.wav"));
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("io"), file, QStringLiteral("io"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.extractingAudio());
        assert(waitForPartialAbove(0));
        // The archive's data cut mid-entry while the worker is parked in
        // it: the next read fails the way an unplugged drive's does.
        fs::resize_file(ioArchive, fs::file_size(ioArchive) / 2);
        local::holdExtractsMidStreamForTesting(false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().contains(QStringLiteral("damaged")));
        assert(!player.damagedInBackup());
        assert(extractsInExtractsDir() == before);
    });

#if !defined(_WIN32)
    // A write that fails on a damaged entry (the disk fills mid-unpack)
    // refuses the track and leaves no file: a write failure is not damage.
    // Provoked with RLIMIT_FSIZE and SIGXFSZ ignored, which fails the
    // write with EFBIG the way a full disk does (the same arrangement as
    // backup_stick_error_paths_test case 13). Nothing is printed while the
    // limit is on: a cout past it would fail and set badbit for the rest.
    runCase("case 35 (a write failure on a damaged entry refuses it, no file left)", [&] {
        namespace local = seabass::infrastructure::local;
        const auto entry = local::browsedBackupEntryFor(
            seabass::pathFromUtf8(damagedPath("Contents/bytes.mp3").toStdString()));
        assert(entry);
        const auto beforeFiles = extractFiles();
        std::string message;
        bool threw = false;
        {
            struct rlimit unlimited
            {
            };
            assert(getrlimit(RLIMIT_FSIZE, &unlimited) == 0);
            const auto xfszBefore = std::signal(SIGXFSZ, SIG_IGN);
            struct rlimit limited = unlimited;
            limited.rlim_cur = 4096;
            assert(setrlimit(RLIMIT_FSIZE, &limited) == 0);
            try {
                local::extractBrowsedBackupFile(*entry);
            } catch (const std::exception &e) {
                threw = true;
                message = e.what();
            }
            assert(setrlimit(RLIMIT_FSIZE, &unlimited) == 0);
            std::signal(SIGXFSZ, xfszBefore);
        }
        assert(threw);
        assert(message.find("could not write") != std::string::npos);
        assert(extractFiles() == beforeFiles);
    });
#endif

    // Another track loaded while a damaged extract is still running: the
    // new track carries no warning, and the cancelled damaged extract
    // leaves nothing.
    runCase("case 36 (a track loaded during a damaged extract has no warning)", [&] {
        namespace local = seabass::infrastructure::local;
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        local::holdExtractsMidStreamForTesting(true);
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("damaged"),
                    damagedPath("Contents/bytes.mp3"), QStringLiteral("damaged"), QString(), QString(), QVariantList{},
                    QString(), true);
        assert(player.extractingAudio());
        assert(waitForPartialAbove(0));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("good"),
                    QString::fromStdString(seabass::pathToUtf8(leadFixture)), QStringLiteral("good"), QString(),
                    QString(), QVariantList{});
        local::holdExtractsMidStreamForTesting(false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.errorMessage().isEmpty());
        assert(!player.damagedInBackup());
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(extractsInExtractsDir() == before);
    });

    // loadFile() of another track clears the damaged warning.
    runCase("case 37 (loadFile clears the damaged warning)", [&] {
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("damaged"),
                    damagedPath("Contents/bytes.mp3"), QStringLiteral("damaged"), QString(), QString(), QVariantList{},
                    QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.damagedInBackup());
        player.loadFile(QStringLiteral("rekordbox"), QString(),
                        QString::fromStdString(seabass::pathToUtf8(leadFixture)), QStringLiteral("file"), QString());
        assert(!player.damagedInBackup());
        assert(player.errorMessage().isEmpty());
        assert(waitUntil([&] { return player.position() > 0; }));
    });

    // A damaged extract the player finds nothing playable in (only zero
    // bytes) is refused with the message from before a damaged entry was
    // played, not only warned about.
    runCase("case 38 (a damaged extract with nothing playable is refused)", [&] {
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("zeros"),
                    damagedPath("Contents/zeros.mp3"), QStringLiteral("zeros"), QString(), QString(), QVariantList{},
                    QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        // The player finds nothing playable in the zeros: the track is
        // refused with the message from before a damaged entry was played,
        // and the warning is gone (it may have shown while the file loaded).
        assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
        assert(player.errorMessage()
               == QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read"));
        assert(!player.damagedInBackup());
        assert(!player.playing());
        player.stop();
        assert(extractsInExtractsDir() == before);
    });

    // The popup's decode of a damaged extract is not kept under the intact
    // entry's key: when the same track loads again and extracts whole, the
    // popup decodes it again instead of showing the short waveform.
    runCase("case 39 (a damaged load's popup decode is not kept: the good load decodes again)", [&] {
        PlaybackController player;
        const QString library = QString::fromStdString(seabass::pathToUtf8(damaged / "Engine Library"));
        const QString file = damagedPath("Contents/bytes.mp3");
        const auto askPopup = [&]() {
            QEventLoop loop;
            QTimer::singleShot(seabass::tests::HangLimitMs, &loop, &QEventLoop::quit);
            QObject::connect(&player, &PlaybackController::detailWaveformChanged, &loop, [&]() {
                if (!player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty()) {
                    loop.quit();
                }
            });
            player.requestDetailWaveform();
            loop.exec();
            return player.detailWaveform().value(QStringLiteral("columns")).toByteArray();
        };
        player.load(QStringLiteral("engine"), library, QStringLiteral("damaged"), file, QStringLiteral("damaged"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(player.damagedInBackup());
        assert(player.errorMessage().isEmpty());
        assert(!askPopup().isEmpty());
        assert(player.audioDetailDecodes() == 1);
        // The archive entry repaired in place, its timestamp restored: the
        // same track now extracts whole, under the same detail-cache key.
        {
            std::fstream archive(damagedArchive, std::ios::binary | std::ios::in | std::ios::out);
            archive.seekg(static_cast<std::streamoff>(bytesFlipAt));
            const char was = static_cast<char>(archive.get());
            archive.seekp(static_cast<std::streamoff>(bytesFlipAt));
            archive.put(static_cast<char>(~was));
        }
        seabass::infrastructure::setLastWriteTime(damagedArchive, damagedArchiveMtime);
        player.stop();
        player.load(QStringLiteral("engine"), library, QStringLiteral("damaged"), file, QStringLiteral("damaged"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(!player.damagedInBackup());
        assert(player.errorMessage().isEmpty());
        assert(!askPopup().isEmpty());
        // Without the fix the damaged decode was kept under the intact
        // entry's key, so the good load does not decode again (1).
        assert(player.audioDetailDecodes() == 2);
    });

    // A damaged extract that loads with a length of 0 and no error of its
    // own (an MP3 of ID3 tags plus zeros) is refused as well: "playing" at
    // 0:00 is not a track.
    runCase("case 40 (a damaged extract loading with length 0 and no error is refused)", [&] {
        const std::size_t before = extractsInExtractsDir();
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("tagged-zeros"),
                    damagedPath("Contents/tagged-zeros.mp3"), QStringLiteral("tagged-zeros"), QString(), QString(),
                    QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        // Loading ended with length 0 and no error: refused with the
        // message from before a damaged entry was played, no warning.
        assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
        assert(player.errorMessage()
               == QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read"));
        assert(!player.damagedInBackup());
        // The player is stopped and lets go of the file: it does not go on
        // "playing" at 0:00 (Qt's FFmpeg player did, until the zeros ran
        // out), and the position stays at the start.
        assert(waitUntil([&] { return !player.playing(); }));
        runEventsFor(1000);
        assert(!player.playing());
        assert(player.position() == 0);
        player.stop();
        assert(extractsInExtractsDir() == before);
    });

    // The player's own error text does not replace the refusal message,
    // whichever of InvalidMedia and errorOccurred reports first.
    runCase("case 41 (the refusal message survives the player's error in either order)", [&] {
        PlaybackController player;
        // The zeros are refused before they reach a player, so the player
        // is made by a good track first: its signals are the ones faked.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("good"),
                    QString::fromStdString(rbFilePath), QStringLiteral("good"), QString(), QString(), QVariantList{},
                    QString(), false);
        assert(waitUntil([&] { return player.findChild<QMediaPlayer *>() != nullptr; }));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("zeros"),
                    damagedPath("Contents/zeros.mp3"), QStringLiteral("zeros"), QString(), QString(), QVariantList{},
                    QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
        const QString refused =
            QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read");
        assert(player.errorMessage() == refused);
        QMediaPlayer *mp = player.findChild<QMediaPlayer *>();
        assert(mp);
        // InvalidMedia first, then the error.
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::InvalidMedia));
        QMetaObject::invokeMethod(mp, "errorOccurred", Q_ARG(QMediaPlayer::Error, QMediaPlayer::ResourceError),
                                  Q_ARG(QString, QStringLiteral("raw backend text")));
        assert(player.errorMessage() == refused);
        // The other order.
        QMetaObject::invokeMethod(mp, "errorOccurred", Q_ARG(QMediaPlayer::Error, QMediaPlayer::ResourceError),
                                  Q_ARG(QString, QStringLiteral("raw backend text")));
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::InvalidMedia));
        assert(player.errorMessage() == refused);
        // The same on a playing track: a damaged extract that plays (the
        // FLAC without a length) is refused when the player reports its
        // error first and InvalidMedia after, and the player's own words
        // do not replace the refusal message.
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("no-length"),
                    damagedPath("Contents/no-length.flac"), QStringLiteral("no-length"), QString(), QString(),
                    QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(player.playing());
        assert(player.damagedInBackup());
        QMetaObject::invokeMethod(mp, "errorOccurred", Q_ARG(QMediaPlayer::Error, QMediaPlayer::ResourceError),
                                  Q_ARG(QString, QStringLiteral("raw backend text")));
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::InvalidMedia));
        assert(player.errorMessage() == refused);
        assert(!player.damagedInBackup());
        player.stop();
    });

    // A refused extract stays loaded, still marked damaged until it is
    // dropped: the popup's failed decode of it is not kept under the
    // intact entry's key, so the same track loaded again after the
    // archive is repaired decodes again (#226 follow-up). This repairs
    // the zeros entry's CRC, so it runs after the cases that need it
    // damaged.
    runCase("case 42 (a refused extract's popup decode is not kept: the repaired load decodes again)", [&] {
        PlaybackController player;
        const QString library = QString::fromStdString(seabass::pathToUtf8(damaged / "Engine Library"));
        const QString file = damagedPath("Contents/zeros.mp3");
        const QString refused =
            QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read");
        player.load(QStringLiteral("engine"), library, QStringLiteral("zeros"), file, QStringLiteral("zeros"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        // Nothing playable in the zeros: refused, and the warning is gone.
        assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
        assert(player.errorMessage() == refused);
        assert(!player.damagedInBackup());
        // The popup on the damaged extract that is still loaded: its
        // decode fails (only zeros) and is not kept.
        player.requestDetailWaveform();
        assert(waitUntil([&] { return player.audioDetailDecodes() == 1; }));
        assert(player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty());
        // The archive entry repaired in place, its timestamp restored: the
        // same track now extracts whole under the same detail-cache key.
        patchCentralCrc(damagedArchive, "Contents/zeros.mp3", zerosCrc);
        seabass::infrastructure::setLastWriteTime(damagedArchive, damagedArchiveMtime);
        // Same size, same mtime: the cached central directory would still
        // hold the old CRC and the entry would extract damaged again.
        seabass::infrastructure::rekordbox::forgetArchiveSource(seabass::pathToUtf8(damagedArchive));
        player.stop();
        player.load(QStringLiteral("engine"), library, QStringLiteral("zeros"), file, QStringLiteral("zeros"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        // Extracted whole this time: not refused, no warning. (Whole
        // zeros are no audio either: the player says so in its own words,
        // as for any file, which is not the refusal of a damaged entry.)
        assert(player.errorMessage() != refused);
        assert(!player.damagedInBackup());
        runEventsFor(500);
        assert(player.errorMessage() != refused);
        player.requestDetailWaveform();
        // Without the fix the failed decode was kept under the intact
        // entry's key, so this load does not decode again (1).
        assert(waitUntil([&] { return player.audioDetailDecodes() == 2; }));
    });

    // A refused track in a list: the player stops and the list does not
    // move on, neither for an MP3 of tags and zeros (which Qt's FFmpeg
    // player played to its end, and on to the next row) nor for zeros as
    // a FLAC (which it went on "playing" at 0:00).
    runCase("case 43 (a refused track in a list stops and does not move on)", [&] {
        const QString refused =
            QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read");
        for (const char *entry : {"Contents/tagged-zeros.mp3", "Contents/zeros.flac"}) {
            const QString file = damagedPath(entry);
            QStandardItemModel list;
            list.setItemRoleNames({{Qt::UserRole + 1, "sourceId"}, {Qt::UserRole + 2, "filePath"},
                                   {Qt::UserRole + 3, "title"}});
            const auto addRow = [&](const QString &id, const QString &path) {
                auto *item = new QStandardItem;
                item->setData(id, Qt::UserRole + 1);
                item->setData(path, Qt::UserRole + 2);
                item->setData(id, Qt::UserRole + 3);
                list.appendRow(item);
            };
            addRow(QStringLiteral("refused"), file);
            addRow(QStringLiteral("next"), QString::fromStdString(seabass::pathToUtf8(leadFixture)));
            PlaybackController player;
            player.setQueue(&list, QStringLiteral("rekordbox"), QString());
            player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("refused"), file,
                        QStringLiteral("refused"), QString(), QString(), QVariantList{}, QString(), true);
            assert(player.currentQueueRow() == 0);
            assert(waitUntil([&] { return !player.extractingAudio(); }));
            assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
            assert(player.errorMessage() == refused);
            assert(waitUntil([&] { return !player.playing(); }));
            // Long enough for the zeros to have run out and the list to
            // have moved on, had the player gone on with them.
            runEventsFor(3000);
            assert(!player.playing());
            assert(player.position() == 0);
            assert(player.currentQueueRow() == 0);
            assert(player.errorMessage() == refused);
            player.stop();
        }
    });

    // A damaged FLAC that plays but whose STREAMINFO states no length:
    // Qt's FFmpeg player loads it with a length of 0 and no error, as it
    // does the zeros, but there is audio in it. It plays, with the warning.
    runCase("case 44 (a damaged FLAC with no length but audio plays, with a warning)", [&] {
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("no-length"),
                    damagedPath("Contents/no-length.flac"), QStringLiteral("no-length"), QString(), QString(),
                    QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(waitUntil([&] { return player.position() > 1000; }));
        assert(player.errorMessage().isEmpty());
        assert(player.damagedInBackup());
        assert(player.playing());
        player.stop();
    });

    // The player's own word is the backstop: a damaged extract of length
    // 0 the player then calls invalid is refused there, stopped, and the
    // end of it does not move a list on.
    runCase("case 45 (a damaged extract the player calls invalid is refused and stopped)", [&] {
        const QString refused =
            QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read");
        const QString file = damagedPath("Contents/no-length.flac");
        QStandardItemModel list;
        list.setItemRoleNames({{Qt::UserRole + 1, "sourceId"}, {Qt::UserRole + 2, "filePath"}});
        for (const QString &path : {file, QString::fromStdString(seabass::pathToUtf8(leadFixture))}) {
            auto *item = new QStandardItem;
            item->setData(path == file ? QStringLiteral("no-length") : QStringLiteral("next"), Qt::UserRole + 1);
            item->setData(path, Qt::UserRole + 2);
            list.appendRow(item);
        }
        PlaybackController player;
        player.setQueue(&list, QStringLiteral("rekordbox"), QString());
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("no-length"), file,
                    QStringLiteral("no-length"), QString(), QString(), QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(player.damagedInBackup());
        assert(player.duration() == 0);
        QMediaPlayer *mp = player.findChild<QMediaPlayer *>();
        assert(mp);
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::InvalidMedia));
        assert(player.errorMessage() == refused);
        assert(!player.damagedInBackup());
        assert(waitUntil([&] { return !player.playing(); }));
        assert(player.currentQueueRow() == 0);
        // The end of the refused track does not load the next row.
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::EndOfMedia));
        runEventsFor(500);
        assert(player.currentQueueRow() == 0);
        assert(player.errorMessage() == refused);
        assert(!player.playing());
        player.stop();
    });

    // "Could not check": the test hook forces the answer a build with no
    // decoder gives, because the hook is read before the decoder check and
    // makes extractCheckAvailable() answer false as well (as an error or
    // the decoder stall timeout in the decoder would be, not by removing
    // the decoder), so the case covers the no-decoder path in every build.
    // The extract's worker does not refuse the damaged track; the old
    // refusal does, once the player's load of it has ended with a length
    // of 0. A tagged-zeros MP3 is refused.
    runCase("case 46 (could not check: a tagged-zeros MP3 is refused once its load ends with length 0)", [&] {
        const std::size_t before = extractsInExtractsDir();
        const QString refused =
            QStringLiteral("this track's audio is damaged in the backup, or the backup cannot be read");
        PlaybackController::forceExtractCheckCouldNotCheckForTesting(true);
        PlaybackController player;
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("tagged-zeros"),
                    damagedPath("Contents/tagged-zeros.mp3"), QStringLiteral("tagged-zeros"), QString(), QString(),
                    QVariantList{}, QString(), true);
        assert(waitUntil([&] { return !player.extractingAudio(); }));
        // The check could not run: the worker did not refuse the track, it
        // went to the player (without the fix the worker refuses here, and
        // no player ever gets a source).
        PlaybackController::forceExtractCheckCouldNotCheckForTesting(false);
        QMediaPlayer *mp = player.findChild<QMediaPlayer *>();
        assert(mp);
        assert(!mp->source().isEmpty());
        // The load of it ended with a length of 0: refused, with the message
        // from before a damaged entry was played, no warning.
        assert(waitUntil([&] { return !player.errorMessage().isEmpty(); }));
        assert(player.errorMessage() == refused);
        assert(!player.damagedInBackup());
        assert(waitUntil([&] { return !player.playing(); }));
        player.stop();
        assert(extractsInExtractsDir() == before);
    });

    // The length-0 refusal for a check that could not run acts only on the
    // first LoadedMedia after the load, not on a later one. A damaged
    // extract whose check could not run (the hook again, as in a build with
    // no decoder) and whose length comes later -- a positive duration
    // reported after the load began is markDurationKnown() -- is not
    // refused when its load then ends with a length of 0: the damaged
    // no-length FLAC plays, with the warning, and stopping it does not
    // refuse it either. Without the first-LoadedMedia limit the length-0
    // LoadedMedia below refuses it.
    runCase("case 47 (a damaged no-length track whose check could not run and whose length comes later is not refused)", [&] {
        const std::size_t before = extractsInExtractsDir();
        const QString file = damagedPath("Contents/no-length.flac");
        PlaybackController::forceExtractCheckCouldNotCheckForTesting(true);
        PlaybackController player;
        // The length comes later than the load, forced deterministically:
        // this runs when the extract lands, after its source is set and
        // before the player's own (queued) signals are delivered, so the
        // positive duration is markDurationKnown() before the first
        // LoadedMedia.
        bool lengthFaked = false;
        QObject::connect(&player, &PlaybackController::extractingAudioChanged, &player, [&] {
            if (lengthFaked || player.extractingAudio()) {
                return;
            }
            lengthFaked = true;
            QMediaPlayer *mp = player.findChild<QMediaPlayer *>();
            assert(mp);
            QMetaObject::invokeMethod(mp, "durationChanged", Q_ARG(qint64, 5000));
        });
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("no-length"), file,
                    QStringLiteral("no-length"), QString(), QString(), QVariantList{}, QString(), true);
        assert(waitUntil([&] { return lengthFaked; }));
        // The check could not run: the worker did not refuse the track, it
        // went to the player.
        PlaybackController::forceExtractCheckCouldNotCheckForTesting(false);
        QMediaPlayer *mp = player.findChild<QMediaPlayer *>();
        assert(mp);
        assert(!mp->source().isEmpty());
        // The load then ends with a length of 0: not the first LoadedMedia
        // after the load, so not refused.
        QMetaObject::invokeMethod(mp, "mediaStatusChanged",
                                  Q_ARG(QMediaPlayer::MediaStatus, QMediaPlayer::LoadedMedia));
        runEventsFor(200);
        assert(player.errorMessage().isEmpty());
        assert(player.damagedInBackup());
        // It plays: the FLAC without a length has audio, and with the check
        // unable to run the player's word is the only one, and it is a
        // length of 0 with no error of its own.
        assert(waitUntil([&] { return player.position() > 0; }));
        assert(player.errorMessage().isEmpty());
        assert(player.damagedInBackup());
        assert(player.duration() == 0);
        player.stop();
        runEventsFor(1000);
        // Stopped, not refused: no message, no warning, not playing.
        assert(player.errorMessage().isEmpty());
        assert(!player.damagedInBackup());
        assert(!player.playing());
        assert(extractsInExtractsDir() == before);
    });

    // #391: the player carries the loaded track's tempo and key from its
    // queue row, and nothing from a row that has none.
    runCase("case 48 (the loaded track's bpm and key come from its queue row)", [&] {
        QStandardItemModel list;
        list.setItemRoleNames({{Qt::UserRole + 1, "sourceId"}, {Qt::UserRole + 2, "filePath"},
                               {Qt::UserRole + 3, "bpm"}, {Qt::UserRole + 4, "key"}});
        const QString file = QString::fromStdString(seabass::pathToUtf8(leadFixture));
        const auto addRow = [&](const QString &id, double bpm, const QString &key) {
            auto *item = new QStandardItem;
            item->setData(id, Qt::UserRole + 1);
            item->setData(file, Qt::UserRole + 2);
            item->setData(bpm, Qt::UserRole + 3);
            item->setData(key, Qt::UserRole + 4);
            list.appendRow(item);
        };
        addRow(QStringLiteral("with"), 127.5, QStringLiteral("8A"));
        addRow(QStringLiteral("without"), 0.0, QString());
        PlaybackController player;
        player.setQueue(&list, QStringLiteral("rekordbox"), QString());
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("with"), file, QStringLiteral("t"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.bpm() == 127.5);
        assert(player.musicKey() == QStringLiteral("8A"));
        player.load(QStringLiteral("rekordbox"), QString(), QStringLiteral("without"), file, QStringLiteral("t"),
                    QString(), QString(), QVariantList{}, QString(), false);
        assert(player.bpm() == 0.0);
        assert(player.musicKey().isEmpty());
        player.stop();
    });

    // #621: closing the backup, as MediaController does it, stops a song
    // from it, and what is read of it later does not keep it open: on
    // Windows Compact could not replace it then.
    runCase("case 49 (a closed backup stays closed, whatever is read of it later)", [&] {
        namespace rb = seabass::infrastructure::rekordbox;
        const QString library = QString::fromStdString(seabass::pathToUtf8(cachePioneer));
        const std::string archive =
            seabass::pathToUtf8(*seabass::infrastructure::local::browsedBackupArchive(cache));
        CoverCache covers(QString::fromStdString(seabass::pathToUtf8(scratch / "closed-covers.db")));
        PlaybackController player;
        const auto loadIt = [&] {
            player.load(QStringLiteral("rekordbox"), library, QString::fromStdString(rbSourceId),
                        QString::fromStdString(rbFilePath), QStringLiteral("t"), QString(), QString(), QVariantList{},
                        QString(), false);
            assert(waitUntil([&] { return !player.extractingAudio(); }));
            assert(player.errorMessage().isEmpty());
        };
        const auto readIt = [&] {
            int answers = 0;
            const auto counting = QObject::connect(&player, &PlaybackController::detailWaveformChanged, &player,
                                                   [&] { ++answers; });
            player.requestDetailWaveform();
            assert(waitUntil([&] { return answers > 0; }));
            QObject::disconnect(counting);
            assert(!covers.cover(QString::fromStdString(rbArtworkPath), 0).isNull());
        };
        loadIt();
        readIt();
        assert(archiveIsHeldOpen(archivePath) && "one reader for all, while the backup is browsed");

        // Another library's song is not this one's business.
        seabass::gui::StickEvents::instance().announceBrowsedBackupClosing(
            QString::fromStdString(seabass::pathToUtf8(damaged)));
        assert(player.hasTrack());
        seabass::gui::StickEvents::instance().announceBrowsedBackupClosing(
            QString::fromStdString(seabass::pathToUtf8(cache)));
        assert(!player.hasTrack() && "the song from the backup stops as it closes");
        rb::forgetArchiveSource(archive);
        assert(waitUntil([&] { return !archiveIsHeldOpen(archivePath); }));

        // Late: a row still shown is clicked, its waveform and cover asked for.
        loadIt();
        readIt();
        player.stop();
        assert(waitUntil([&] { return !archiveIsHeldOpen(archivePath); }));

        // Browsed again, it is shared again.
        rb::archiveSourceOpened(archive);
        assert(!covers.cover(QString::fromStdString(rbArtworkPath), 0).isNull());
        assert(archiveIsHeldOpen(archivePath));
        rb::forgetArchiveSource(archive);
        assert(!archiveIsHeldOpen(archivePath));
    });

    fs::remove_all(scratch);
    std::cout << "browsed_backup_browse_test: all cases passed\n";
    return 0;
}
