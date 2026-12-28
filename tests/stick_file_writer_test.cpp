// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The one writer of a stick's files (#524, #525): what lands is what was
// given, a large file is sent on to the stick every megabyte and a small
// one never, and the file is closed later unless it is given up.

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_file_writer.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure;
namespace fs = std::filesystem;

namespace
{
std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::string bytes(std::size_t size)
{
    std::string data(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<char>((i * 2654435761u) >> 13);
    }
    return data;
}

void give(StickFileWriter &out, const std::string &data, std::size_t piece)
{
    for (std::size_t at = 0; at < data.size(); at += piece) {
        out.append(std::as_bytes(std::span(data.data() + at, std::min(piece, data.size() - at))));
    }
}
}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_stick_file_writer_test";
    fs::remove_all(root);
    fs::create_directories(root);
    constexpr std::size_t MB = std::size_t{1} << 20;
    static_assert(StickFileWriter::SettleBytes == MB);

    // ---- The bytes, and how often a file is sent on ----
    {
        std::size_t settled = 0;
        stick_backup::archiveSettleFailsForTesting() = [&] {
            ++settled;
            return 0;
        };
        const struct
        {
            std::size_t size;
            std::size_t piece;
            std::size_t settles;
        } cases[] = {{0, MB, 0},          {1, MB, 0},           {MB - 1, MB, 0},     {MB - 1, 4096, 0}, {MB, MB, 1},
                     {MB + 1, MB, 1},     {MB, 4096, 1},        {3 * MB + 5, MB, 3}, {3 * MB, 65536, 3},
                     {4 * MB, 4 * MB, 1}, {2 * MB, 700'000, 1}};
        for (const auto &c : cases) {
            settled = 0;
            const fs::path file = root / "song.mp3";
            const std::string data = bytes(c.size);
            {
                std::ofstream(file, std::ios::binary) << bytes(5 * MB);  // longer: nothing of it may stay
            }
            {
                StickFileWriter out(file, seabass::pathToUtf8(file));
                give(out, data, c.piece);
                out.finish();
            }
            assert(settled == c.settles);
            assert(readAll(file) == data);
        }
        stick_backup::archiveSettleFailsForTesting() = {};
        std::cout << "case bytes (what was given lands; sent on every megabyte, a small file never) OK\n";
    }

    // ---- A stick that refuses the write is said at once ----
    {
        // The files of the case above are closed by other threads, which a
        // busy machine may not have come to: only this case's count here.
        drainDeferredCloses();
        stick_backup::archiveSettleFailsForTesting() = [] { return EIO; };
        bool threw = false;
        try {
            const fs::path file = root / "refused.mp3";
            StickFileWriter out(file, seabass::pathToUtf8(file));
            give(out, bytes(2 * MB), MB);
        } catch (const stick_backup::ArchiveIoError &) {
            threw = true;
        }
        stick_backup::archiveSettleFailsForTesting() = {};
        assert(threw);
        assert(deferredClosesPending() == 0);
        std::cout << "case refused OK\n";
    }

    // ---- Closed later: read, renamed and given its time before that; given up: closed at once ----
    {
        drainDeferredCloses();
        setDeferredCloseDelayForTesting(200);
        const fs::path temp = root / "a.jpg.tmp";
        const fs::path name = root / "a.jpg";
        {
            StickFileWriter out(temp, seabass::pathToUtf8(name));
            give(out, "a cover", 100);
            out.finish();
        }
#if !defined(_WIN32)
        assert(deferredClosesPending() == 1);
#endif
        assert(readAll(temp) == "a cover");
        fs::rename(temp, name);
        const auto time = fs::file_time_type::clock::now() - std::chrono::hours(5000);
        fs::last_write_time(name, time);
        const auto given = fs::last_write_time(name);
        drainDeferredCloses();
        assert(readAll(name) == "a cover" && fs::last_write_time(name) == given && !fs::exists(temp));

        {
            StickFileWriter out(temp, seabass::pathToUtf8(name));
            give(out, "half of it", 100);
        }
        assert(deferredClosesPending() == 0);
        assert(fs::remove(temp));

        // A database by the name it will have, or by its first bytes given in pieces.
        {
            StickFileWriter out(temp, seabass::pathToUtf8(root / "hm.db"));
            out.finish();
        }
        assert(deferredClosesPending() == 0);
        {
            StickFileWriter out(temp, seabass::pathToUtf8(root / "library"));
            give(out, std::string("SQLite format 3\0and the rest", 28), 5);
            out.finish();
        }
        assert(deferredClosesPending() == 0);
        setDeferredCloseDelayForTesting(0);
        std::cout << "case closed later (or at once: given up, or a database) OK\n";
    }

    // ---- Given its name only while it is the file that was written ----
    {
        const fs::path temp = root / "track.mp3.tmp";
        const fs::path name = root / "track.mp3";
        const auto write = [&temp, &name] {
            StickFileWriter out(temp, seabass::pathToUtf8(name));
            give(out, "the new one", 100);
            out.finish();
        };
        std::ofstream(name, std::ios::binary) << "the old one";
        std::error_code error;
        write();
        assert(placeWrittenFile(temp, name, 11, error) == WrittenFilePlaced::Yes && !error);
        assert(readAll(name) == "the new one" && !fs::exists(temp));

        // A folder there, a file at the name or not: neither is touched.
        fs::create_directory(temp);
        assert(placeWrittenFile(temp, name, 11, error) == WrittenFilePlaced::NotOurs);
        assert(readAll(name) == "the new one" && fs::is_directory(temp));
        fs::remove(name);
        assert(placeWrittenFile(temp, name, 11, error) == WrittenFilePlaced::NotOurs);
        assert(!fs::exists(name) && fs::is_directory(temp));
        fs::remove(temp);

        // Another size; gone; a name that takes no file.
        write();
        assert(placeWrittenFile(temp, name, 12, error) == WrittenFilePlaced::NotOurs && !fs::exists(name));
        // Gone is no other program's doing: a pulled stick looks like that.
        assert(placeWrittenFile(root / "none.tmp", name, 0, error) == WrittenFilePlaced::Gone && !fs::exists(name));
        assert(error == std::errc::no_such_file_or_directory);
        assert(placeWrittenFile(root / "no folder" / "none.tmp", name, 0, error) == WrittenFilePlaced::Gone);
        assert(error == std::errc::no_such_file_or_directory);
        fs::create_directories(name / "not empty");
        assert(placeWrittenFile(temp, name, 11, error) == WrittenFilePlaced::Refused && error);
        assert(readAll(temp) == "the new one" && fs::is_directory(name / "not empty"));
#if !defined(_WIN32)
        // A link, to a file of that size.
        fs::remove_all(name);
        fs::rename(temp, root / "elsewhere.mp3");
        fs::create_symlink(root / "elsewhere.mp3", temp);
        assert(placeWrittenFile(temp, name, 11, error) == WrittenFilePlaced::NotOurs && !fs::exists(name));
#endif
        std::cout << "case placed (a folder, a link or another size at the temporary name is not) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all cases passed\n";
    return 0;
}
