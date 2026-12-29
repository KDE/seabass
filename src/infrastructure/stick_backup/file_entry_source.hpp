// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <optional>
#include <filesystem>
#include <span>
#include <system_error>

#include "infrastructure/paths/shared_read_stream.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"

namespace seabass::infrastructure::stick_backup
{

// A file on the stick, read into the archive.
//
// There were two of these, identical, both born in the same commit
// (1aa153b4) -- one in backup_stick.cpp for the ordinary file loop and
// one in sqlite_db_set.cpp for database members. Nothing had made them
// disagree until readFailed() was added to the first for the salvage
// work and not to the second, and the difference cost a data-loss bug
// within a day: a database whose read stopped at 128 KiB of 268 KiB was
// stored as 0 bytes and reported as captured, because the copy that
// could not tell a refusal from an ending was the one reading it.
//
// So: one class, in a header both can reach. A hardening applied here
// is applied to every reader of a stick. One of them: the file is opened
// so that it can still be deleted and renamed while it is read (see
// SharedReadStream), because on Windows a plain ifstream made a writer
// committing at that moment fail.
class FileEntrySource : public EntrySource
{
public:
    // Between: the file is let go of after every Slice and taken again for
    // the next, for a -wal or -journal (#515). Whoever writes the database
    // deletes such a file and makes it again, and on FAT32 and exFAT its name
    // stays taken until the last reader closes it: a journal held for the
    // whole of its way into the archive (0.65 s for 50 MB from memory,
    // measured on Windows) comes near the 1.4 s after which SQLite gives up,
    // and that program's save fails. Held a slice at a time, the wait is one
    // short read, whatever the size of the journal.
    //
    // What is read is then not certain to be one file: it can be gone or
    // another one at the next slice. It is the caller's to read it twice and
    // compare, as captureDbSet() does for the writes into an open file.
    enum class Hold
    {
        Throughout,
        LetGoBetween,
    };
    static constexpr std::size_t Slice = 256 * 1024;

    explicit FileEntrySource(const std::filesystem::path &path, Hold hold = Hold::Throughout)
        : m_path(path), m_in(path), m_hold(hold)
    {
    }

    // Whether the file opened at all. Asked before the first read.
    bool ok() const { return static_cast<bool>(m_in); }

    // Whether a read FAILED, as against reaching the end of the file.
    //
    // Not decided by the stream's flags, because they do not say it on
    // every platform. libstdc++ sets badbit when read(2) fails; libc++
    // sets failbit and eofbit, exactly what a clean end of file sets
    // (measured 2026-09-23: A1's damaged m.db on Linux, bad=1; EISDIR on
    // macOS, bad=0 fail=1 eof=1). A guard on badbit alone fires on the
    // maintainer's machine and never on a user's Mac.
    //
    // So a read that comes back short asks the filesystem instead: a file
    // that still claims more bytes than were read did not end, the device
    // stopped giving them. One whose size cannot be read is treated the
    // same, unless it is gone. One that is now no longer than what was
    // read really ended --
    // which includes a file something shrank mid-read, the healthy-stick
    // writer that captureDbSet retries rather than calls a fault.
    //
    // Latched, because the caller reads in a loop and asks afterwards.
    bool readFailed() const { return m_readFailed; }

    std::size_t read(std::span<std::byte> out) override
    {
        if (m_hold == Hold::Throughout) {
            return readOpen(out);
        }
        std::size_t got = 0;
        while (got < out.size() && !m_readFailed && !m_ended && takeAgain()) {
            const std::size_t want = std::min(Slice, out.size() - got);
            const std::size_t came = readOpen(out.subspan(got, want));
            m_in.close();
            // A journal that grew as it was read, not a device that refuses: the
            // next slice is a plain read again.
            m_careful.reset();
            got += came;
            if (came < want) {
                break;
            }
        }
        return got;
    }

private:
    std::size_t readOpen(std::span<std::byte> out)
    {
        if (m_readFailed) {
            return 0;  // the device refused; nothing after the refusal is this file's next bytes
        }
        if (!m_careful) {
            m_in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
            const auto got = static_cast<std::size_t>(m_in.gcount());
            m_offset += got;
            if (got == out.size() || !(m_in.bad() || claimsMoreThan(m_offset))) {
                return got;
            }
            if (!openCareful()) {
                m_readFailed = true;
                return got;
            }
            return got + readCarefully(out.subspan(got));
        }
        return readCarefully(out);
    }

    // The file where it was let go of. False when it cannot be had: gone, or
    // on its way out in somebody else's hands ("access denied"), is a writer,
    // and the file has ended. So is one that is there and does not open: a
    // scanner has it for itself. Anything else is the device.
    bool takeAgain()
    {
        if (m_in) {
            return true;
        }
        m_in.open(m_path);
        if (m_in) {
            m_in.seekg(static_cast<std::streamoff>(m_offset));
        }
        if (m_in) {
            return true;
        }
        std::error_code ec;
        static_cast<void>(std::filesystem::file_size(m_path, ec));
        m_ended = !ec || ec == std::errc::no_such_file_or_directory || ec == std::errc::permission_denied;
        m_readFailed = !m_ended;
        return false;
    }

    // A read that fails loses more than the bytes that could not be read.
    // The kernel reads ahead in windows of 128 KiB and more, one refused
    // page fails the whole window, and a 1 MiB read that runs into it
    // hands back nothing of the pages before the refusal either. Measured
    // on a stick with its FAT chains cut (issue #36): export.pdb had
    // 96 KiB readable and the archive got 0; a track had 25.9 MiB
    // readable and got 25.0.
    //
    // So after the first failure the rest of the file is read a page at
    // a time, from where the good bytes ended, through an unbuffered
    // stream so that each request is exactly one page, until the page
    // that really refuses. Only after a failure: a read that succeeds
    // never gets here.
    static constexpr std::size_t Page = 4096;

    // The file on the stick still says it is longer than `offset`, or
    // cannot say how long it is. A file that is gone has ended: a
    // rollback journal deleted by a commit mid-read is the writer
    // captureDbSet retries, not a device refusing (its case 4 went from
    // reliably Unstable to half the time ReadError when this said
    // otherwise).
    bool claimsMoreThan(std::uint64_t offset) const
    {
#if defined(_WIN32)
        // The open file is asked, not the path: a journal deleted while
        // it is read is "delete pending" by its path on Windows, and
        // every question about the path is refused until this stream
        // lets go -- which read as a device refusing. The open file
        // still says how long it is, deleted or not.
        if (const auto size = m_in.sizeNow()) {
            return *size > offset;
        }
        return true;
#else
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(m_path, ec);
        if (ec) {
            return ec != std::errc::no_such_file_or_directory;
        }
        return size > offset;
#endif
    }

    bool openCareful()
    {
        m_careful.emplace();
        m_careful->open(m_path, /*unbuffered=*/true);
        m_careful->seekg(static_cast<std::streamoff>(m_offset));
        return static_cast<bool>(*m_careful);
    }

    std::size_t readCarefully(std::span<std::byte> out)
    {
        std::size_t got = 0;
        while (got < out.size()) {
            const std::size_t want = std::min(Page, out.size() - got);
            m_careful->read(reinterpret_cast<char *>(out.data() + got), static_cast<std::streamsize>(want));
            const auto n = static_cast<std::size_t>(m_careful->gcount());
            got += n;
            m_offset += n;
            if (n < want) {
                // The page that refused, or the end of the file: see
                // readFailed() for how the two are told apart.
                m_readFailed = m_careful->bad() || claimsMoreThan(m_offset);
                break;
            }
        }
        return got;
    }

    std::filesystem::path m_path;
    SharedReadStream m_in;
    std::optional<SharedReadStream> m_careful;
    std::uint64_t m_offset = 0;
    bool m_readFailed = false;
    Hold m_hold;
    bool m_ended = false;
};

}  // namespace seabass::infrastructure::stick_backup
