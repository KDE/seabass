// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/taglib_metadata_probe.hpp"

#include "domain/mp3_lead_in.hpp"
#include "infrastructure/audio/embedded_artwork.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/read_only_taglib_stream.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <atomic>
#include <filesystem>
#include <string>
#include <utility>

#include <taglib/wavproperties.h>
#include <taglib/mp4properties.h>
#include <taglib/flacproperties.h>
#include <taglib/aiffproperties.h>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/mpegproperties.h>
#include <taglib/tag.h>
#include <taglib/tstring.h>

namespace seabass::infrastructure::audio
{

namespace
{

std::string toStdString(const TagLib::String &s)
{
    return s.isEmpty() ? std::string() : s.to8Bit(true);  // true == UTF-8
}

// True when TagLib had to compute the length from stream size and
// bitrate instead of reading a real one. That is exactly the MPEG case
// with no Xing/VBRI header: TagLib::XingHeader covers both, so a null
// xingHeader() is the precise test. Every other container we meet
// (MP4/M4A, FLAC, Ogg, WAV) reports a length from its own header, which
// is exact.
bool durationIsEstimated(TagLib::AudioProperties *properties)
{
    auto *mpeg = dynamic_cast<TagLib::MPEG::Properties *>(properties);
    return mpeg != nullptr && mpeg->xingHeader() == nullptr;
}

std::atomic<std::uint64_t> filesOpened{0};

}  // namespace

std::uint64_t tagLibProbesForTesting()
{
    return filesOpened.load();
}

std::optional<application::FileMetadata> TagLibMetadataProbe::read(const std::string &absoluteFilePath)
{
    return look(absoluteFilePath).metadata;
}

std::string TagLibMetadataProbe::readBy() const
{
    return "TagLib " + std::to_string(TAGLIB_MAJOR_VERSION) + "." + std::to_string(TAGLIB_MINOR_VERSION);
}

application::MetadataLook TagLibMetadataProbe::look(const std::string &absoluteFilePath)
{
    // readAudioProperties = true, Average style: Accurate would scan the
    // whole file, which on a USB stick costs far more than it buys --
    // and it still cannot turn a headerless VBR length into an exact
    // one, which is what durationIsEstimated exists to flag.
    //
    // Fast would not make a sample-rate-only read cheaper. Measured with
    // TagLib 1.13 on 50 MP3s (2026-09-30): Fast, Average and Accurate
    // each read the same 6.4 MB in the same 615 read calls, 128 KiB per
    // file, because MPEG::Properties does not consult the style there.
    // Most of those bytes are the ID3v2 tag (93 KiB on average, the cover
    // art), which FileRef parses whatever the style. A caller that wants
    // only the rate and must be quick on a USB stick needs a reader that
    // skips the tag, not a different style.
    // TagLib::FileName is const char* on POSIX and, on Windows, a class
    // whose const char* constructor reads the ANSI code page; the
    // fs::path's c_str() is the wchar_t* its other constructor takes.
    const std::filesystem::path path = longPathSafe(pathFromUtf8(absoluteFilePath));
    ReadOnlyTagLibStream stream(path);
    if (stream.get()->isOpen()) {
        ++filesOpened;
    }
    TagLib::FileRef file(stream.get(), true, TagLib::AudioProperties::Average);
    if (file.isNull() || file.file() == nullptr || !file.file()->isValid()) {
        return {std::nullopt, stream.readWell()};
    }

    application::FileMetadata metadata;

    if (TagLib::Tag *tag = file.tag()) {
        metadata.title = toStdString(tag->title());
        metadata.artist = toStdString(tag->artist());
        metadata.album = toStdString(tag->album());
    }

    // Only what readEmbeddedArtwork() would give.
    metadata.hasArtwork = canHoldArtwork(absoluteFilePath) && hasPicture(*file.file());

    TagLib::AudioProperties *properties = file.audioProperties();
    const int lengthMs = properties != nullptr ? properties->lengthInMilliseconds() : 0;
    if (lengthMs <= 0) {
        // TagLib::File::isValid() above only says "opened and parsed far
        // enough to hand back an object" -- a four-byte text file named
        // .mp3 passes it and yields properties with a zero length. A
        // file we cannot get a playing length from is useless to every
        // caller here (DuplicateTrackFinder refuses to group a track
        // with no duration at all), so report it the same way as a file
        // that could not be opened rather than handing back a Track-
        // shaped object full of zeroes that reads as real data.
        return {std::nullopt, stream.readWell()};
    }

    metadata.durationSeconds = lengthMs / 1000.0;
    metadata.bitrate = properties->bitrate();
    metadata.sampleRate = properties->sampleRate();
    metadata.durationIsEstimated = durationIsEstimated(properties);

    // The lead-in (#50) with the rest, so the stick's metadata cache
    // holds it and a later pass opens the file no more. Its own 16 KB
    // read after the tag rather than TagLib's: TagLib parses the Xing
    // header but not the LAME extension after it.
    if (domain::hasMp3Extension(absoluteFilePath)) {
        fillMp3LeadIn(metadata, absoluteFilePath);
    }

    return {std::move(metadata), false};
}

void fillMp3LeadIn(application::FileMetadata &metadata, const std::string &absoluteFilePath)
{
    // Only an answer is "looked": a file that could not be read now (a
    // stick hiccup between TagLib's read and this one) would otherwise be
    // cached as having no lead-in for its size and mtime, for good.
    const Mp3LeadInLook look = lookForMp3LeadIn(absoluteFilePath);
    metadata.mp3LeadInRead = look.looked;
    metadata.mp3LeadIn = look.leadIn;
}

int bitsPerSampleOf(const std::string &absoluteFilePath)
{
    const std::filesystem::path path = longPathSafe(pathFromUtf8(absoluteFilePath));
    ReadOnlyTagLibStream stream(path);
    TagLib::FileRef file(stream.get(), true, TagLib::AudioProperties::Fast);
    if (file.isNull() || file.file() == nullptr || !file.file()->isValid()) {
        return 0;
    }
    TagLib::AudioProperties *properties = file.audioProperties();
    if (const auto *wav = dynamic_cast<TagLib::RIFF::WAV::Properties *>(properties)) {
        return wav->bitsPerSample();
    }
    if (const auto *aiff = dynamic_cast<TagLib::RIFF::AIFF::Properties *>(properties)) {
        return aiff->bitsPerSample();
    }
    if (const auto *flac = dynamic_cast<TagLib::FLAC::Properties *>(properties)) {
        return flac->bitsPerSample();
    }
    if (const auto *mp4 = dynamic_cast<TagLib::MP4::Properties *>(properties)) {
        return mp4->codec() == TagLib::MP4::Properties::ALAC ? mp4->bitsPerSample() : 0;
    }
    return 0;
}

}  // namespace seabass::infrastructure::audio
