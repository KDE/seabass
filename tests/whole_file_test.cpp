// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// readWholeFile(): part of a file never passes for all of it (#296), and
// the readers that stand on it say so in their own terms: an analysis file
// is damaged rather than short of cues, an archive is not written with a
// cut file in it, and the analysis backup names what it could not read.
// The undo record's side is in filesystem_backup_store_error_paths_test.

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/zip_archive_writer.hpp"

#include "scratch_path.hpp"

using seabass::pathToUtf8;
using seabass::infrastructure::readStopsAtForTesting;
using seabass::infrastructure::readWholeFile;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return haystack.find(needle) != std::string::npos;
}

// The read of `path` stops after `bytes`, for as long as this lives.
struct ReadStops
{
    ReadStops(const fs::path &path, std::size_t bytes)
    {
        readStopsAtForTesting() = [target = pathToUtf8(path), bytes](const std::string &read) -> std::optional<std::size_t> {
            return read == target ? std::optional<std::size_t>(bytes) : std::nullopt;
        };
    }
    ~ReadStops() { readStopsAtForTesting() = nullptr; }
    ReadStops(const ReadStops &) = delete;
    ReadStops &operator=(const ReadStops &) = delete;
};

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_whole_file_test";
    fs::remove_all(root);
    const fs::path file = root / "file.bin";
    const std::string content("a\0b\r\n\x1a" "c", 7);
    writeFile(file, content);

    {
        std::string why = "untouched";
        bool opened = false;
        assert(readWholeFile(file, &why, &opened) == content && opened && why == "untouched");
        writeFile(root / "empty.bin", "");
        const auto empty = readWholeFile(root / "empty.bin");
        assert(empty && empty->empty() && "an empty file is whole");
        std::cout << "case: a whole file and an empty one OK\n";
    }

    {
        std::string why;
        bool opened = true;
        assert(!readWholeFile(root / "none.bin", &why, &opened) && !opened && contains(why, "does not open (" + std::generic_category().message(ENOENT) + ")"));
        for (const std::size_t stop : {std::size_t{0}, std::size_t{3}}) {
            const ReadStops stops(file, stop);
            opened = false;
            assert(!readWholeFile(file, &why, &opened) && "a read that stopped is not the file");
            assert(opened && contains(why, std::to_string(stop) + " of its 7 bytes came"));
        }
        std::cout << "case: a missing file and one whose read stops OK\n";
    }

    // Written to between the look at its size and the end of the read.
    {
        const fs::path growing = root / "growing.bin";
        writeFile(growing, "first");
        readStopsAtForTesting() = [&](const std::string &) -> std::optional<std::size_t> {
            std::ofstream(growing, std::ios::binary | std::ios::app) << " and more";
            return std::nullopt;
        };
        std::string why;
        const auto read = readWholeFile(growing, &why);
        readStopsAtForTesting() = nullptr;
        assert(!read && contains(why, "grew"));
        assert(readWholeFile(growing) == "first and more");
        std::cout << "case: a file that grows while it is read OK\n";

        readStopsAtForTesting() = [&](const std::string &) -> std::optional<std::size_t> {
            fs::resize_file(growing, 5);
            return 5;
        };
        const auto shrunk = readWholeFile(growing, &why);
        readStopsAtForTesting() = nullptr;
        assert(!shrunk && contains(why, "it changed while it was read"));
        std::cout << "case: a file that shrinks while it is read OK\n";
    }

    // An analysis file: not there is no cues, cut short is damage.
    {
        const fs::path pioneer = root / "PIONEER";
        const std::string relative = "USBANLZ/P001/ANLZ0000.EXT";
        writeFile(pioneer / relative, "PMAI and the rest");
        seabass::infrastructure::rekordbox::FilesystemAnlzSource source(pathToUtf8(pioneer));
        bool damaged = false;
        assert(source.read(relative, &damaged) == "PMAI and the rest" && !damaged);
        assert(!source.read("USBANLZ/P001/ANLZ0001.EXT", &damaged) && !damaged);
        const ReadStops stops(pioneer / relative, 4);
        assert(!source.read(relative, &damaged) && "the part that came is not handed on");
        assert(damaged);
        assert(!source.read(relative) && "nor to a reader that does not ask");
        // A folder where the file belongs: Linux and macOS open it, Windows
        // does not. And a link to itself, which opens nowhere.
        fs::create_directories(pioneer / "USBANLZ" / "P002" / "ANLZ0000.EXT");
        damaged = false;
        assert(!source.read("USBANLZ/P002/ANLZ0000.EXT", &damaged) && damaged);
#if !defined(_WIN32)
        fs::create_symlink("ANLZ0002.EXT", pioneer / "USBANLZ" / "P001" / "ANLZ0002.EXT");
        damaged = false;
        if (source.read("USBANLZ/P001/ANLZ0002.EXT", &damaged) || !damaged) {
            std::cerr << "an analysis file that does not open was taken for one not there\n";
            return 1;
        }
        // A link to nowhere: something is there under that name.
        fs::create_symlink("ANLZ0004.EXT", pioneer / "USBANLZ" / "P001" / "ANLZ0003.EXT");
        damaged = false;
        if (source.read("USBANLZ/P001/ANLZ0003.EXT", &damaged) || !damaged) {
            std::cerr << "a link to nowhere was taken for an analysis file not there\n";
            return 1;
        }
#endif
        std::cout << "case: an analysis file cut short, or not to be opened, is damaged; one not there is not OK\n";
    }

    // The cue reader, asked by a caller that does not ask for damage: a file
    // of the pair cut short is refused, never read as one without cues.
    {
        using namespace seabass::infrastructure::rekordbox;
        const fs::path pioneer = root / "cues" / "PIONEER";
        const fs::path set = pioneer / "USBANLZ" / "P001";
        const std::string analyzePath = "/PIONEER/USBANLZ/P001/ANLZ0000.DAT";
        // The file header alone: an analysis file with no section in it.
        const std::string header = std::string("PMAI\0\0\0\x1c\0\0\0\x1c", 12) + std::string(16, '\0');
        writeFile(set / "ANLZ0000.DAT", header);
        writeFile(set / "ANLZ0000.EXT", header);
        FilesystemAnlzSource source(pathToUtf8(pioneer));
        const auto whole = readAnalysisFileCues(source, analyzePath);
        assert(whole && whole->empty() && "precondition: both files whole read as no cues");
        for (const char *name : {"ANLZ0000.EXT", "ANLZ0000.DAT"}) {
            const ReadStops stops(set / name, 10);
            std::string refusal;
            try {
                readAnalysisFileCues(source, analyzePath);
            } catch (const AnalysisFileUnreadable &e) {
                refusal = e.what();
            }
            if (!contains(refusal, name) || !contains(refusal, "could not be read whole")) {
                std::cerr << "a cut " << name << " was not refused: \"" << refusal << "\"\n";
                return 1;
            }
            bool damaged = false;
            readAnalysisFileCues(source, analyzePath, nullptr, &damaged);
            assert(damaged && "a caller that asks is told");
        }
        std::cout << "case: the cues of an analysis file cut short are refused OK\n";
    }

    {
        const fs::path dir = root / "to-zip";
        writeFile(dir / "one.txt", "all of it");
        const ReadStops stops(dir / "one.txt", 3);
        std::string refusal;
        try {
            seabass::infrastructure::writeZipArchive(dir, root / "out.zip");
        } catch (const std::runtime_error &e) {
            refusal = e.what();
        }
        assert(contains(refusal, "one.txt") && contains(refusal, "3 of its 9 bytes came"));
        std::cout << "case: an archive refuses a file cut short OK\n";
    }

    {
        const fs::path pioneer = root / "backup" / "PIONEER";
        const fs::path dat = pioneer / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        writeFile(dat, "PMAI and the rest");
        const ReadStops stops(dat, 5);
        std::string error;
        assert(!seabass::infrastructure::local::readAnlzAnalysisForBackup(
            pioneer, "library", "/PIONEER/USBANLZ/P001/ANLZ0000.DAT", 1, &error, true, nullptr));
        assert(contains(error, "ANLZ0000.DAT") && contains(error, "5 of its 17 bytes came"));
        std::cout << "case: the analysis backup names the file it could not read OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
