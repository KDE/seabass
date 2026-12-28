// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/embedded_artwork.hpp"
#include "infrastructure/audio/read_only_taglib_stream.hpp"

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <taglib/aifffile.h>
#include <taglib/attachedpictureframe.h>
#include <taglib/flacfile.h>
#include <taglib/id3v2framefactory.h>
#include <taglib/flacpicture.h>
#include <taglib/id3v2tag.h>
#include <taglib/mp4file.h>
#include <taglib/mpegfile.h>
#include <taglib/opusfile.h>
#include <taglib/tfile.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>
#include <taglib/tstring.h>
#include <taglib/xiphcomment.h>

#include <algorithm>
#include <cctype>
#include <set>

namespace seabass::infrastructure::audio
{

namespace
{

std::string toStdString(const TagLib::ByteVector &bytes)
{
    return std::string(bytes.data(), bytes.size());
}

// A file can carry several pictures -- front cover, back cover, a photo
// of the artist. A player shows the front cover, so that is what a
// rebuilt library should hold; anything else only if there is no front.
TagLib::ByteVector fromId3(TagLib::ID3v2::Tag *tag)
{
    if (tag == nullptr) {
        return {};
    }
    const TagLib::ID3v2::FrameList &frames = tag->frameList("APIC");
    TagLib::ByteVector fallback;
    for (const TagLib::ID3v2::Frame *frame : frames) {
        const auto *picture = dynamic_cast<const TagLib::ID3v2::AttachedPictureFrame *>(frame);
        if (picture == nullptr || picture->picture().isEmpty()) {
            continue;
        }
        if (picture->type() == TagLib::ID3v2::AttachedPictureFrame::FrontCover) {
            return picture->picture();
        }
        if (fallback.isEmpty()) {
            fallback = picture->picture();
        }
    }
    return fallback;
}

TagLib::ByteVector fromPictures(const TagLib::List<TagLib::FLAC::Picture *> &pictures)
{
    TagLib::ByteVector fallback;
    for (const TagLib::FLAC::Picture *picture : pictures) {
        if (picture == nullptr || picture->data().isEmpty()) {
            continue;
        }
        if (picture->type() == TagLib::FLAC::Picture::FrontCover) {
            return picture->data();
        }
        if (fallback.isEmpty()) {
            fallback = picture->data();
        }
    }
    return fallback;
}

// By the file's type rather than by TagLib::FileRef: the picture lives in a
// format-specific place, and TagLib 1.x has no format-agnostic way to ask
// for it. The bytes are shared with the file's tag, not copied.
TagLib::ByteVector pictureOf(TagLib::File &file)
{
    if (!file.isValid()) {
        return {};
    }
    if (auto *mp3 = dynamic_cast<TagLib::MPEG::File *>(&file)) {
        return fromId3(mp3->ID3v2Tag());
    }
    // AIFF and WAV keep their ID3v2 tag in a chunk of the file ("ID3 " /
    // "id3 "), not at its start, so each needs its own container reader.
    // Read through MPEG::File, as they were, an AIFF's cover was never
    // found (embedded_artwork_test, case 13); a WAV's was, but by way of
    // a reader for a different format.
    if (auto *aiff = dynamic_cast<TagLib::RIFF::AIFF::File *>(&file)) {
        return aiff->hasID3v2Tag() ? fromId3(aiff->tag()) : TagLib::ByteVector();
    }
    if (auto *wav = dynamic_cast<TagLib::RIFF::WAV::File *>(&file)) {
        return wav->hasID3v2Tag() ? fromId3(wav->ID3v2Tag()) : TagLib::ByteVector();
    }
    if (auto *flac = dynamic_cast<TagLib::FLAC::File *>(&file)) {
        const TagLib::ByteVector picture = fromPictures(flac->pictureList());
        return picture.isEmpty() && flac->hasID3v2Tag() ? fromId3(flac->ID3v2Tag()) : picture;
    }
    if (auto *mp4 = dynamic_cast<TagLib::MP4::File *>(&file)) {
        if (mp4->tag() == nullptr) {
            return {};
        }
        const TagLib::MP4::ItemMap &items = mp4->tag()->itemMap();
        const auto cover = items.find("covr");
        if (cover == items.end()) {
            return {};
        }
        const TagLib::MP4::CoverArtList covers = cover->second.toCoverArtList();
        for (const TagLib::MP4::CoverArt &art : covers) {
            if (!art.data().isEmpty()) {
                return art.data();
            }
        }
        return {};
    }
    // Ogg Vorbis and Opus carry the cover as a METADATA_BLOCK_PICTURE
    // comment. These were opened as FLAC::File, which looks for "fLaC"
    // where an Ogg stream has "OggS", so no Ogg file ever gave a cover.
    if (auto *vorbis = dynamic_cast<TagLib::Ogg::Vorbis::File *>(&file)) {
        return vorbis->tag() != nullptr ? fromPictures(vorbis->tag()->pictureList()) : TagLib::ByteVector();
    }
    if (auto *opus = dynamic_cast<TagLib::Ogg::Opus::File *>(&file)) {
        return opus->tag() != nullptr ? fromPictures(opus->tag()->pictureList()) : TagLib::ByteVector();
    }
    return {};
}

// The extension in lower case, with its dot.
std::string extensionOf(const std::string &audioFile)
{
    std::string extension = audioFile.substr(std::min(audioFile.size(), audioFile.find_last_of("./\\")));
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension;
}

}  // namespace

bool hasPicture(TagLib::File &file)
{
    return !pictureOf(file).isEmpty();
}

bool canHoldArtwork(const std::string &file)
{
    // Whatever TagLib's own choice by name (TagLib::FileRef) opens with
    // tags that hold a picture: a file told to have a cover is read here.
    static const std::set<std::string> extensions{".mp3",  ".aac", ".aiff", ".aif", ".aifc", ".wav", ".wave",
                                                  ".flac", ".m4a", ".mp4",  ".m4b", ".ogg",  ".opus"};
    return extensions.contains(extensionOf(file));
}

std::string readEmbeddedArtwork(const std::string &audioFile)
{
    // The concrete type by extension, and without the audio properties,
    // which FileRef would have to be told to leave out for each type.
    const std::string extension = extensionOf(audioFile);
    if (!canHoldArtwork(audioFile)) {
        return {};
    }
    // TagLib::FileName is const char* on POSIX and, on Windows, a class
    // whose const char* constructor reads the ANSI code page; the
    // fs::path's c_str() is the wchar_t* its other constructor takes.
    ReadOnlyTagLibStream stream(longPathSafe(pathFromUtf8(audioFile)));
    const auto pictureIn = [](TagLib::File &&file) { return toStdString(pictureOf(file)); };
    if (extension == ".mp3" || extension == ".aac") {
#if TAGLIB_MAJOR_VERSION >= 2
        return pictureIn(TagLib::MPEG::File(stream.get(), false));
#else
        return pictureIn(TagLib::MPEG::File(stream.get(), TagLib::ID3v2::FrameFactory::instance(), false));
#endif
    }
    if (extension == ".aiff" || extension == ".aif" || extension == ".aifc") {
        return pictureIn(TagLib::RIFF::AIFF::File(stream.get(), false));
    }
    if (extension == ".wav" || extension == ".wave") {
        return pictureIn(TagLib::RIFF::WAV::File(stream.get(), false));
    }
    if (extension == ".flac") {
#if TAGLIB_MAJOR_VERSION >= 2
        return pictureIn(TagLib::FLAC::File(stream.get(), false));
#else
        return pictureIn(TagLib::FLAC::File(stream.get(), TagLib::ID3v2::FrameFactory::instance(), false));
#endif
    }
    if (extension == ".ogg") {
        return pictureIn(TagLib::Ogg::Vorbis::File(stream.get(), false));
    }
    if (extension == ".opus") {
        return pictureIn(TagLib::Ogg::Opus::File(stream.get(), false));
    }
    return pictureIn(TagLib::MP4::File(stream.get(), false));
}

bool hasEmbeddedArtwork(const std::string &audioFile)
{
    return !readEmbeddedArtwork(audioFile).empty();
}

}  // namespace seabass::infrastructure::audio
