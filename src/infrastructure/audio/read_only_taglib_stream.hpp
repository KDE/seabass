// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>

#include <taglib/taglib.h>
#include <taglib/tbytevector.h>
#include <taglib/tfilestream.h>

namespace seabass::infrastructure::audio
{

// An audio file for TagLib to read, opened for reading only.
//
// Handed a file by name, TagLib opens it for reading AND writing ("rb+",
// falling back to "rb" when that is refused), whatever the caller means
// to do with it. On a FAT stick mounted with `flush`, which is how a
// desktop mounts a USB stick, closing a file opened for writing waits for
// the stick whether anything was written or not: about a tenth of a
// second per file, against a fraction of a millisecond read-only. Every
// read of a track's tags, length, rate, sample count or cover goes
// through one of these instead.
//
// Constructed first and kept for as long as the TagLib::File reading it:
// the file reads through the stream and does not own it.
//
//     ReadOnlyTagLibStream stream(path);
//     TagLib::FileRef file(stream.get(), true, TagLib::AudioProperties::Average);
//
// A file that cannot be opened gives a stream that is not open, and the
// TagLib::File built on it is null or not valid, as it was for a name.
class ReadOnlyTagLibStream
{
public:
    // TagLib::FileName is const char* on POSIX and, on Windows, a class
    // whose const char* constructor reads the ANSI code page; the
    // fs::path's c_str() is the wchar_t* its other constructor takes.
    explicit ReadOnlyTagLibStream(const std::filesystem::path &path) : m_stream(path.c_str(), /*openReadOnly=*/true) {}

    ReadOnlyTagLibStream(const ReadOnlyTagLibStream &) = delete;
    ReadOnlyTagLibStream &operator=(const ReadOnlyTagLibStream &) = delete;

    TagLib::IOStream *get() { return &m_stream; }

    // Whether the file opened and every read so far gave what the file
    // has. TagLib takes a read the stick refused for the end of the file
    // and says nothing.
    bool readWell() const { return m_stream.isOpen() && !m_stream.cutShort; }

    // Tests: from this place on every read is refused, as by a bad sector.
    // Negative: none is.
    static std::atomic<long long> &refusedFromForTesting()
    {
        static std::atomic<long long> place{-1};
        return place;
    }

private:
#if TAGLIB_MAJOR_VERSION >= 2
    using BlockLength = std::size_t;
#else
    using BlockLength = unsigned long;
#endif

    class Stream : public TagLib::FileStream
    {
    public:
        using TagLib::FileStream::FileStream;

        TagLib::ByteVector readBlock(BlockLength length) override
        {
            BlockLength given = length;
            if (const long long refused = refusedFromForTesting().load(); refused >= 0) {
                const long long left = std::max(0LL, refused - static_cast<long long>(tell()));
                given = static_cast<BlockLength>(std::min(static_cast<unsigned long long>(length), static_cast<unsigned long long>(left)));
            }
            TagLib::ByteVector block = TagLib::FileStream::readBlock(given);
            if (block.size() < length && tell() < this->length()) {
                cutShort = true;
            }
            return block;
        }

        bool cutShort = false;
    };

    Stream m_stream;
};

}  // namespace seabass::infrastructure::audio
