// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// playbackShiftFor() over the committed MP3s in tests/fixtures/mp3-lead-in:
// what the player adds to cues and beat grids to put them on the
// timeline it plays on (#50).
//
//   playback_timeline_test FIXTURE_DIR

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "scratch_path.hpp"
#include "domain/matching_policy.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

using seabass::domain::MatchingPolicy;
using seabass::domain::Mp3LeadIn;
using seabass::infrastructure::audio::GridTimeline;
using seabass::infrastructure::audio::PlaybackShift;
using seabass::infrastructure::audio::playbackShiftFor;
using seabass::infrastructure::audio::readMp3LeadIn;

namespace
{

bool near(double a, double b)
{
    return std::fabs(a - b) < 0.001;
}

std::string readWholeFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// Puts the policy back however the test leaves it.
struct PolicyRestore
{
    bool was = MatchingPolicy::correctMp3CueTiming();
    ~PolicyRestore() { MatchingPolicy::setCorrectMp3CueTiming(was); }
};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: playback_timeline_test FIXTURE_DIR\n";
        return 2;
    }
    const std::string dir = std::string(argv[1]) + "/";
    const PolicyRestore restore;
    MatchingPolicy::setCorrectMp3CueTiming(true);

    // A LAME file at 44.1 kHz: rekordbox counts 2257 samples (51.179 ms)
    // more than Engine. A rekordbox library's cues and grid both come
    // down by that; an Engine library's grid is already on the playback
    // timeline and only its cues (kept on rekordbox's) move.
    constexpr double Lame44100Ms = -2257 * 1000.0 / 44100;
    {
        const auto leadIn = readMp3LeadIn(dir + "lame-cbr-44100.mp3");
        assert(leadIn);
        const PlaybackShift rb = playbackShiftFor(leadIn, true, GridTimeline::Rekordbox);
        assert(near(rb.cuesMs, Lame44100Ms));
        assert(near(rb.beatsMs, Lame44100Ms));
        const PlaybackShift engine = playbackShiftFor(leadIn, true, GridTimeline::Engine);
        assert(near(engine.cuesMs, Lame44100Ms));
        assert(engine.beatsMs == 0.0);
    }

    // FFmpeg's Lavc file: the tag frame is skipped by both, so only the
    // trimmed delay separates them, 1105 samples (25.057 ms).
    {
        const auto leadIn = readMp3LeadIn(dir + "ffmpeg-lavc-44100.mp3");
        assert(leadIn);
        const PlaybackShift rb = playbackShiftFor(leadIn, true, GridTimeline::Rekordbox);
        assert(near(rb.cuesMs, -1105 * 1000.0 / 44100));
        assert(near(rb.beatsMs, -1105 * 1000.0 / 44100));
    }

    // No tag frame at all: the two decoders agree, nothing moves.
    {
        const auto leadIn = readMp3LeadIn(dir + "lame-notag-44100.mp3");
        assert(leadIn);
        const PlaybackShift rb = playbackShiftFor(leadIn, true, GridTimeline::Rekordbox);
        assert(rb.cuesMs == 0.0 && rb.beatsMs == 0.0);
    }

    // The correction switched off leaves everything where the libraries
    // hold it, and a file whose lead-in could not be read is not guessed at.
    {
        const auto leadIn = readMp3LeadIn(dir + "lame-cbr-44100.mp3");
        const PlaybackShift off = playbackShiftFor(leadIn, false, GridTimeline::Rekordbox);
        assert(off.cuesMs == 0.0 && off.beatsMs == 0.0);
        const PlaybackShift unread = playbackShiftFor(std::nullopt, true, GridTimeline::Rekordbox);
        assert(unread.cuesMs == 0.0 && unread.beatsMs == 0.0);
    }

    // By path: the policy and the extension gate what is read.
    {
        const PlaybackShift byPath = playbackShiftFor(dir + "lame-cbr-44100.mp3", GridTimeline::Rekordbox);
        assert(near(byPath.cuesMs, Lame44100Ms));
        assert(near(byPath.beatsMs, Lame44100Ms));
        const PlaybackShift wav = playbackShiftFor(dir + "silence.wav", GridTimeline::Rekordbox);
        assert(wav.cuesMs == 0.0 && wav.beatsMs == 0.0);
        const PlaybackShift missing = playbackShiftFor(dir + "not-there.mp3", GridTimeline::Rekordbox);
        assert(missing.cuesMs == 0.0 && missing.beatsMs == 0.0);
        MatchingPolicy::setCorrectMp3CueTiming(false);
        const PlaybackShift off = playbackShiftFor(dir + "lame-cbr-44100.mp3", GridTimeline::Rekordbox);
        assert(off.cuesMs == 0.0 && off.beatsMs == 0.0);
        MatchingPolicy::setCorrectMp3CueTiming(true);
    }

    // An archive-only MP3 (#226): the entry's first bytes read out of a
    // browsed backup's archive give the file's real cue shift -- also
    // when the archive stores the entry deflated, which Zip64Reader
    // inflates on read. The archive here holds the LAME fixture
    // deflated, under a browsed-backup root marker, and the track's path
    // is no file on disk.
    {
        namespace fs = std::filesystem;
        namespace local = seabass::infrastructure::local;
        using seabass::infrastructure::stick_backup::Compression;
        using seabass::infrastructure::stick_backup::PosixArchiveFile;
        using seabass::infrastructure::stick_backup::Zip64Writer;
        using seabass::infrastructure::stick_backup::zip::bytesOf;

        const fs::path scratch = seabass::testing::scratchRoot() / "playback-timeline-test";
        fs::remove_all(scratch);
        fs::create_directories(scratch / "cache" / "Contents");
        const fs::path archive = scratch / "backup.zip";
        const std::string mp3 = readWholeFile(dir + "lame-cbr-44100.mp3");
        {
            PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            writer.addFileFromMemory("Contents/track.mp3", 1700000000, bytesOf(mp3), nullptr, Compression::Deflate);
            writer.finish("{}", "manifest.json", 1700000000);
        }
        assert(local::writeBrowsedBackupMarker(scratch / "cache", archive, scratch / "cache"));
        const std::string archiveOnly = seabass::pathToUtf8(scratch / "cache" / "Contents" / "track.mp3");
        assert(!fs::exists(seabass::pathFromUtf8(archiveOnly)));

        // Ranges read through the deflated entry are the file's own bytes.
        const auto entry = local::browsedBackupEntryFor(seabass::pathFromUtf8(archiveOnly));
        assert(entry);
        const auto whole = local::readBrowsedBackupFileRange(*entry, 0, 1u << 20);
        assert(whole && *whole == mp3);
        const auto middle = local::readBrowsedBackupFileRange(*entry, 1000, 4096);
        assert(middle && *middle == mp3.substr(1000, 4096));
        assert(local::readBrowsedBackupFileRange(*entry, mp3.size(), 10) == std::string());

        // And the shift it gives is the file's real one, not nothing.
        const PlaybackShift rb = playbackShiftFor(archiveOnly, GridTimeline::Rekordbox);
        assert(near(rb.cuesMs, Lame44100Ms));
        assert(near(rb.beatsMs, Lame44100Ms));
        const PlaybackShift engine = playbackShiftFor(archiveOnly, GridTimeline::Engine);
        assert(near(engine.cuesMs, Lame44100Ms));
        assert(engine.beatsMs == 0.0);
        fs::remove_all(scratch);
        std::cout << "a deflated archive entry gives its real cue shift OK\n";
    }

    // An archive-only MP3 with more than 1 MB of ID3v2 tags at its start
    // (a big cover art): the tag size is read from each tag's header,
    // consecutive tags are followed, and the lead-in window is read past
    // the last one, so the archive gives the same shift as the disk file.
    // Two tags here, 600 KB and 900 KB.
    {
        namespace fs = std::filesystem;
        namespace local = seabass::infrastructure::local;
        using seabass::infrastructure::stick_backup::Compression;
        using seabass::infrastructure::stick_backup::PosixArchiveFile;
        using seabass::infrastructure::stick_backup::Zip64Writer;
        using seabass::infrastructure::stick_backup::zip::bytesOf;

        const auto syncsafe = [](std::uint32_t v) {
            std::string out;
            out.push_back(static_cast<char>((v >> 21) & 0x7f));
            out.push_back(static_cast<char>((v >> 14) & 0x7f));
            out.push_back(static_cast<char>((v >> 7) & 0x7f));
            out.push_back(static_cast<char>(v & 0x7f));
            return out;
        };
        const auto id3Tag = [&](std::uint32_t contentBytes) {
            std::string tag = "ID3";
            tag.push_back(static_cast<char>(4));   // version 2.4
            tag.push_back(static_cast<char>(0));
            tag.push_back(static_cast<char>(0));   // no flags
            tag += syncsafe(contentBytes);
            tag.append(contentBytes, 'x');         // the "cover"
            return tag;
        };

        const fs::path scratch = seabass::testing::scratchRoot() / "playback-timeline-bigtag-test";
        fs::remove_all(scratch);
        fs::create_directories(scratch / "cache" / "Contents");
        const fs::path archive = scratch / "backup.zip";
        const std::string tagged = id3Tag(600'000) + id3Tag(900'000) + readWholeFile(dir + "lame-cbr-44100.mp3");

        // The same file on disk, for its shift.
        const fs::path diskFile = scratch / "big-tag.mp3";
        {
            std::ofstream out(diskFile, std::ios::binary);
            out << tagged;
        }
        const PlaybackShift disk = playbackShiftFor(seabass::pathToUtf8(diskFile), GridTimeline::Rekordbox);
        assert(near(disk.cuesMs, Lame44100Ms));
        assert(near(disk.beatsMs, Lame44100Ms));

        {
            PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            writer.addFileFromMemory("Contents/big-tag.mp3", 1700000000, bytesOf(tagged), nullptr, Compression::Deflate);
            writer.finish("{}", "manifest.json", 1700000000);
        }
        assert(local::writeBrowsedBackupMarker(scratch / "cache", archive, scratch / "cache"));
        const std::string archiveOnly = seabass::pathToUtf8(scratch / "cache" / "Contents" / "big-tag.mp3");
        assert(!fs::exists(seabass::pathFromUtf8(archiveOnly)));

        const PlaybackShift fromArchive = playbackShiftFor(archiveOnly, GridTimeline::Rekordbox);
        assert(near(fromArchive.cuesMs, disk.cuesMs));
        assert(near(fromArchive.beatsMs, disk.beatsMs));
        assert(near(fromArchive.cuesMs, Lame44100Ms));
        const PlaybackShift engineGrid = playbackShiftFor(archiveOnly, GridTimeline::Engine);
        assert(near(engineGrid.cuesMs, disk.cuesMs));
        assert(engineGrid.beatsMs == 0.0);
        fs::remove_all(scratch);
        std::cout << "an archive entry with 1.5 MB of ID3v2 tags gives the disk file's shift OK\n";
    }

#ifdef __linux__
    // Asked on the GUI thread, and for every cued MP3 of a browsed
    // backup: tags of 20 MB are jumped over in the archive, not read.
    {
        namespace fs = std::filesystem;
        using namespace seabass::infrastructure::stick_backup;
        const auto bytesReadSoFar = [] {
            std::ifstream in("/proc/self/io");
            std::string name;
            unsigned long long bytes = 0;
            in >> name >> bytes;
            assert(name == "rchar:");
            return bytes;
        };
        const fs::path scratch = seabass::testing::scratchRoot() / "playback-timeline-reads-test";
        fs::remove_all(scratch);
        fs::create_directories(scratch / "cache");
        std::string tagged = "ID3\x04";
        tagged += std::string(2, '\0') + std::string("\x0a\x00\x00\x00", 4) + std::string(20u << 20, 'x');
        tagged += readWholeFile(dir + "lame-cbr-44100.mp3");
        {
            PosixArchiveFile file(scratch / "backup.zip", PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            writer.addFileFromMemory("track.mp3", 1700000000, zip::bytesOf(tagged), nullptr, Compression::Store);
            writer.finish("{}", "manifest.json", 1700000000);
        }
        assert(seabass::infrastructure::local::writeBrowsedBackupMarker(scratch / "cache", scratch / "backup.zip",
                                                                        scratch / "cache"));
        const unsigned long long before = bytesReadSoFar();
        const PlaybackShift shift =
            playbackShiftFor(seabass::pathToUtf8(scratch / "cache" / "track.mp3"), GridTimeline::Rekordbox);
        const unsigned long long read = bytesReadSoFar() - before;
        std::cout << "20 MB of ID3v2 tags in an archive: " << read << " bytes read for the shift\n";
        assert(near(shift.cuesMs, Lame44100Ms));
        assert(read < 200'000);
        fs::remove_all(scratch);
    }
#endif

    std::cout << "playback_timeline_test: all passed\n";
    return 0;
}
