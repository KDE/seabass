// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Exercises TagLibMetadataProbe against MP3s built byte by byte (see
// tests/mp3_fixture.hpp) rather than checked-in fixtures: the
// interesting cases are precisely the ones a normal encoder never
// produces on demand, above all a VBR stream with no Xing header.
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <taglib/fileref.h>
#include <taglib/tag.h>

#include "infrastructure/audio/read_only_taglib_stream.hpp"
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#include "mp3_fixture.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::infrastructure::audio::TagLibMetadataProbe;
using namespace seabass::test_fixture::mp3;
namespace fs = std::filesystem;

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_taglib_metadata_probe_test";
    fs::remove_all(root);
    fs::create_directories(root);

    TagLibMetadataProbe probe;

    // Case 1: a file with a Xing header reports a real length, and must
    // NOT be flagged estimated -- this is the case the unreferenced-file
    // cleanup is allowed to act on.
    {
        const int frames = 40;
        const fs::path path = root / "xing.mp3";
        writeMp3(path, frames, true);

        auto metadata = probe.read(seabass::pathToUtf8(path));
        assert(metadata.has_value());
        assert(!metadata->durationIsEstimated);
        assert(std::abs(metadata->durationSeconds - expectedSeconds(frames)) < 0.01);
        assert(metadata->bitrate == 128);
        assert(metadata->sampleRate == SampleRate);
        // An .mp3 has its lead-in read with the rest (#50): a Xing frame here.
        assert(metadata->mp3LeadInRead);
        assert(metadata->mp3LeadIn && metadata->mp3LeadIn->infoFrame);
        std::cout << "case 1 (Xing header -> exact duration, not estimated) OK\n";
    }

    // Case 2: the same stream without a Xing header. TagLib falls back to
    // size/bitrate, which happens to be close here because every frame is
    // the same size -- the point is not the number but the flag, since a
    // real VBR file would be seconds out and would then be excluded from
    // deletion. See FileMetadata::durationIsEstimated.
    {
        const int frames = 40;
        const fs::path path = root / "plain.mp3";
        writeMp3(path, frames, false);

        auto metadata = probe.read(seabass::pathToUtf8(path));
        assert(metadata.has_value());
        assert(metadata->durationIsEstimated);
        assert(metadata->durationSeconds > 0.0);
        assert(metadata->mp3LeadInRead);
        assert(metadata->mp3LeadIn && !metadata->mp3LeadIn->infoFrame);
        assert(metadata->bitrate == 128);
        std::cout << "case 2 (no Xing header -> duration flagged estimated) OK\n";
    }

    // Case 3: tags come back. Written with TagLib itself, so this tests
    // our own plumbing (field mapping, UTF-8 conversion) rather than
    // re-testing TagLib's ID3 writer. The non-ASCII title is deliberate:
    // TagLib::String::to8Bit() defaults to Latin-1 and would mangle it.
    {
        const fs::path path = root / "tagged.mp3";
        writeMp3(path, 40, true);
        {
            TagLib::FileRef file(path.c_str());  // TagLib::FileName takes wchar_t on Windows, char elsewhere
            assert(!file.isNull());
            file.tag()->setTitle(TagLib::String("Una Hora M\xc3\xa1s", TagLib::String::UTF8));
            file.tag()->setArtist("The Rocketman");
            file.tag()->setAlbum("Prototype EP");
            assert(file.save());
        }

        auto metadata = probe.read(seabass::pathToUtf8(path));
        assert(metadata.has_value());
        assert(metadata->title == "Una Hora M\xc3\xa1s");
        assert(metadata->artist == "The Rocketman");
        assert(metadata->album == "Prototype EP");
        // Tagging must not have cost us the audio properties.
        assert(metadata->durationSeconds > 0.0);
        assert(metadata->bitrate == 128);
        std::cout << "case 3 (title/artist/album round-trip, UTF-8 intact) OK\n";
    }

    // Case 4: an untagged file is a successful read with empty strings,
    // not a failure -- callers still want its duration and bitrate.
    {
        const fs::path path = root / "untagged.mp3";
        writeMp3(path, 40, true);

        auto metadata = probe.read(seabass::pathToUtf8(path));
        assert(metadata.has_value());
        assert(metadata->title.empty());
        assert(metadata->artist.empty());
        assert(metadata->durationSeconds > 0.0);
        std::cout << "case 4 (no tags -> empty strings, properties still read) OK\n";
    }

    // Case 5: the two ways a real stick disappoints us -- a file that is
    // not audio at all, and a path that is not there. Both are ordinary
    // answers (nullopt), never exceptions, because a catalog row pointing
    // at a deleted file is normal.
    {
        writeBytes(root / "notaudio.mp3", std::vector<unsigned char>{'n', 'o', 'p', 'e'});
        assert(!probe.read(seabass::pathToUtf8(root / "notaudio.mp3")).has_value());
        assert(!probe.read(seabass::pathToUtf8(root / "does-not-exist.mp3")).has_value());
        std::cout << "case 5 (garbage file and missing file -> nullopt) OK\n";
    }

    // Case 6 (#50): the lead-in step stores "looked" only for a file it
    // could read. A file that is not an MP3 inside is an answer (no
    // lead-in), cached for its size and mtime; one that could not be
    // opened, as on a stick hiccup, is no answer, and is read again
    // next time rather than cached as having none.
    {
        writeBytes(root / "text.mp3", std::vector<unsigned char>{'n', 'o', 'p', 'e'});
        seabass::application::FileMetadata text;
        seabass::infrastructure::audio::fillMp3LeadIn(text, seabass::pathToUtf8(root / "text.mp3"));
        assert(text.mp3LeadInRead && !text.mp3LeadIn && "read, and no lead-in: an answer");

        seabass::application::FileMetadata gone;
        seabass::infrastructure::audio::fillMp3LeadIn(gone, seabass::pathToUtf8(root / "gone.mp3"));
        assert(!gone.mp3LeadInRead && "could not be opened: not looked");
        assert(!gone.mp3LeadIn);
        std::cout << "case 6 (an unreadable file is not stored as looked) OK\n";
    }

    // Case 7: look() tells a file without a length, which may be
    // remembered, from one that could not be opened, which may not.
    {
        writeBytes(root / "zeros.mp3", std::vector<unsigned char>(50000, 0));
        const auto zeros = probe.look(seabass::pathToUtf8(root / "zeros.mp3"));
        assert(!zeros.metadata && zeros.noLength);
        const auto gone = probe.look(seabass::pathToUtf8(root / "gone.mp3"));
        assert(!gone.metadata && !gone.noLength);
        writeMp3(root / "whole.mp3", 40, true);
        const auto whole = probe.look(seabass::pathToUtf8(root / "whole.mp3"));
        assert(whole.metadata && !whole.noLength);
        std::cout << "case 7 (no length is told from a file that cannot be read) OK\n";
    }

    // Case 8: a stick that refuses to read on halfway through a file. TagLib
    // takes that for the end of it and finds no length, which must not be
    // remembered of the file.
    {
        const std::string zeros = seabass::pathToUtf8(root / "zeros.mp3");
        auto &refusedFrom = seabass::infrastructure::audio::ReadOnlyTagLibStream::refusedFromForTesting();
        refusedFrom = 20000;
        const auto refused = probe.look(zeros);
        refusedFrom = -1;
        assert(!refused.metadata && !refused.noLength);
        assert(probe.look(zeros).noLength && "read to its end, it is an answer");
        std::cout << "case 8 (a refused read is not a file without a length) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all taglib_metadata_probe_test cases passed\n";
    return 0;
}
