// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Lifting a lost cover out of a stick backup: by name, which is a
// checksum and therefore exact, and -- when even the name is gone -- by
// asking a backed-up library what art it holds for the same audio file.

#include "infrastructure/stick_backup/backup_artwork_lookup.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cassert>
#include <functional>
#include <map>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <span>
#include <system_error>
#include <vector>

#include "gui/artwork_rescue_sources.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/system/process_liveness.hpp"
#include "scratch_path.hpp"

#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

namespace fs = std::filesystem;
using namespace seabass::infrastructure::stick_backup;

namespace
{

std::string jpeg(const std::string &payload)
{
    return std::string("\xFF\xD8\xFF", 3) + payload;
}

void writeFile(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A stick backup holding one Engine library: one artwork file, and a
// database that says which track it belongs to.
void writeBackup(const fs::path &archive, const std::string &artworkName, const std::string &image,
                 const std::string &trackPath, const std::vector<std::uint8_t> &hash)
{
    const fs::path staging = archive.parent_path() / "staging";
    fs::remove_all(staging);
    const fs::path db = staging / "m.db";
    fs::create_directories(staging);
    sqlite3 *handle = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
    auto exec = [&](const std::string &sql) {
        assert(sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    exec("CREATE TABLE AlbumArt (id INTEGER PRIMARY KEY, hash BLOB);");
    exec("CREATE TABLE Track (id INTEGER PRIMARY KEY, albumArtId INTEGER, path TEXT);");
    sqlite3_stmt *insert = nullptr;
    assert(sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (id, hash) VALUES (1, ?);", -1, &insert, nullptr)
           == SQLITE_OK);
    sqlite3_bind_blob(insert, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    assert(sqlite3_step(insert) == SQLITE_DONE);
    sqlite3_finalize(insert);
    exec("INSERT INTO Track (id, albumArtId, path) VALUES (1, 1, '../" + trackPath + "');");
    sqlite3_close(handle);

    const std::string dbBytes = [&] {
        std::ifstream in(db, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }();

    std::error_code removeEc;
    fs::remove(archive, removeEc);
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    const auto bytesOf = [](const std::string &text) {
        return std::span<const std::byte>(reinterpret_cast<const std::byte *>(text.data()), text.size());
    };
    writer.addFileFromMemory("Engine Library/Artwork/" + artworkName + ".jpg", 1'700'000'000, bytesOf(image));
    writer.addFileFromMemory("Engine Library/Database2/m.db", 1'700'000'000, bytesOf(dbBytes));
    // The lookup never reads the manifest, but an archive has one.
    writer.finish("seabass-stick-manifest\t1\tid\tOLDSTICK\tcomplete\t1700000000\t\t0\n",
                  std::string(ManifestEntryName), 1'700'000'000);
    fs::remove_all(staging);
}

// A backup of an older library, which keeps each cover in its AlbumArt row
// beside a hash written as hex text, and has no Artwork/ files at all.
void writeDatabaseArtworkBackup(const fs::path &archive, const std::string &trackPath, const std::string &hashText,
                                const std::string &image)
{
    const fs::path staging = archive.parent_path() / "staging";
    fs::remove_all(staging);
    const fs::path db = staging / "m.db";
    fs::create_directories(staging);
    sqlite3 *handle = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
    auto exec = [&](const std::string &sql) {
        assert(sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    exec("CREATE TABLE AlbumArt (id INTEGER PRIMARY KEY AUTOINCREMENT, hash TEXT, albumArt BLOB);");
    exec("CREATE TABLE Track (id INTEGER PRIMARY KEY, albumArtId INTEGER, path TEXT);");
    sqlite3_stmt *insert = nullptr;
    assert(sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (id, hash, albumArt) VALUES (1, ?, ?);", -1, &insert,
                              nullptr)
           == SQLITE_OK);
    sqlite3_bind_text(insert, 1, hashText.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(insert, 2, image.data(), static_cast<int>(image.size()), SQLITE_TRANSIENT);
    assert(sqlite3_step(insert) == SQLITE_DONE);
    sqlite3_finalize(insert);
    exec("INSERT INTO Track (id, albumArtId, path) VALUES (1, 1, '../" + trackPath + "');");
    sqlite3_close(handle);

    const std::string dbBytes = [&] {
        std::ifstream in(db, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }();
    std::error_code removeEc;
    fs::remove(archive, removeEc);
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    writer.addFileFromMemory("Engine Library/Database2/m.db", 1'700'000'000,
                             std::span<const std::byte>(reinterpret_cast<const std::byte *>(dbBytes.data()),
                                                        dbBytes.size()));
    writer.finish("seabass-stick-manifest\t1\tid\tOLDERSTICK\tcomplete\t1700000000\t\t0\n",
                  std::string(ManifestEntryName), 1'700'000'000);
    fs::remove_all(staging);
}

struct LibraryTrack
{
    std::string path;
    std::string image;  // in the AlbumArt row, as an older library keeps it
};

// A backup of a library with these tracks and `padding` bytes besides, so
// that its database is extracted in more than one piece.
void writeLibraryBackup(const fs::path &archive, const std::vector<LibraryTrack> &tracks, std::size_t padding = 0,
                        bool walMode = false, Compression compression = Compression::Store)
{
    const fs::path staging = archive.parent_path() / "staging";
    fs::remove_all(staging);
    fs::create_directories(staging);
    const fs::path db = staging / "m.db";
    sqlite3 *handle = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
    const auto exec = [&](const std::string &sql) {
        assert(sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    if (walMode) {
        exec("PRAGMA journal_mode=WAL;");
    }
    exec("CREATE TABLE AlbumArt (id INTEGER PRIMARY KEY, hash TEXT, albumArt BLOB);");
    exec("CREATE TABLE Track (id INTEGER PRIMARY KEY, albumArtId INTEGER, path TEXT);");
    exec("CREATE TABLE Padding (bytes BLOB);");
    const auto insert = [&](const std::string &sql, const std::string &bytes) {
        sqlite3_stmt *statement = nullptr;
        assert(sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK);
        sqlite3_bind_blob(statement, 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
        assert(sqlite3_step(statement) == SQLITE_DONE);
        sqlite3_finalize(statement);
    };
    for (const LibraryTrack &track : tracks) {
        insert("INSERT INTO AlbumArt (hash, albumArt) VALUES ('0123', ?);", track.image);
        exec("INSERT INTO Track (albumArtId, path) VALUES (last_insert_rowid(), '../" + track.path + "');");
    }
    insert("INSERT INTO Padding VALUES (?);", seabass::testing::incompressible(padding));
    sqlite3_close(handle);

    std::ifstream in(db, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    assert((bytes[18] == 2) == walMode);
    std::error_code ec;
    fs::remove(archive, ec);
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    writer.addFileFromMemory("Engine Library/Database2/m.db", 1'700'000'000,
                             std::span<const std::byte>(reinterpret_cast<const std::byte *>(bytes.data()), bytes.size()),
                             nullptr, compression);
    writer.finish("seabass-stick-manifest\t1\tid\tSTICK\tcomplete\t1700000000\t\t0\n",
                  std::string(ManifestEntryName), 1'700'000'000);
    fs::remove_all(staging);
}

std::size_t entriesIn(const fs::path &folder)
{
    std::error_code ec;
    const fs::directory_iterator it(folder, ec);
    return ec ? 0 : static_cast<std::size_t>(std::distance(fs::begin(it), fs::end(it)));
}

// The databases extracted from backups that are on disk now.
int extractsOnDisk()
{
    int count = 0;
    for (const auto &entry : fs::recursive_directory_iterator(rescueFolder())) {
        count += entry.path().filename() == "m.db" ? 1 : 0;
    }
    return count;
}

// Sees every extract while it is made, and stops at the end of a case.
struct ExtractWatch
{
    explicit ExtractWatch(std::function<void(const RescueExtractStep &)> also = {})
    {
        rescueExtractHookForTesting() = [this, also](const RescueExtractStep &step) {
            if (step.complete) {
                ++completed[seabass::pathToUtf8(step.archive.filename())];
            } else {
                ++pieces;
                largestPiece = std::max(largestPiece, step.pieceBytes);
            }
            if (also) {
                also(step);
            }
        };
    }
    ~ExtractWatch() { rescueExtractHookForTesting() = {}; }

    std::map<std::string, int> completed;
    int pieces = 0;
    std::size_t largestPiece = 0;
};

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_artwork_lookup_test";
    fs::remove_all(root);
    fs::create_directories(root);
    seabass::testing::sandboxSeabassHome(root / "home");
    // A temporary folder of this test's own: nothing may turn up in it.
    const fs::path temp = root / "temp";
    fs::create_directories(temp);
    for (const char *variable : {"TMPDIR", "TMP", "TEMP"}) {
        seabass::testing::detail::setPathEnv(variable, temp);
    }
    assert(fs::equivalent(fs::temp_directory_path(), temp));

    const std::vector<std::uint8_t> hash(20, 0x5A);
    const std::string name = seabass::infrastructure::engine::artworkFileName(hash);
    const std::string image = jpeg("A-COVER-FROM-A-BACKUP");
    const fs::path archive = root / "OLDSTICK.zip";
    writeBackup(archive, name, image, "Contents/Artist/Album/song.mp3", hash);

    // 1. By name: the file the database is asking for, proven by the name
    //    being the hash of the bytes.
    {
        BackupArtworkLookup lookup({archive});
        assert(lookup.has(name));
        assert(lookup.find(name) == image);
        assert(lookup.find("nothing-by-this-name").empty());
        std::cout << "case 1 (a lost artwork file comes back out of a backup by name) OK\n";
    }

    // 2. By track: the row lost its hash, so there is no name to ask for.
    //    A backed-up library that knows the same audio file answers with
    //    whatever cover it kept for it.
    {
        BackupArtworkLookup lookup({archive});
        assert(lookup.findForTrack("Contents/Artist/Album/song.mp3") == image);
        assert(lookup.findForTrack("Contents/Artist/Album/not-in-any-backup.mp3").empty());
        assert(lookup.findForTrack("").empty());
        std::cout << "case 2 (a backed-up library answers for the same track when the hash is gone) OK\n";
    }

    // 3. A backup that is not there, or not a readable archive, is one
    //    fewer place to look and never an error.
    {
        writeFile(root / "TORN.zip", "not a zip at all");
        BackupArtworkLookup lookup({root / "missing.zip", root / "TORN.zip", archive});
        assert(lookup.find(name) == image);
        std::cout << "case 3 (an unreadable backup is skipped, not fatal) OK\n";
    }

    // 4. A backup of a library that kept its covers in the database: the
    //    image comes out of the backed-up row itself.
    {
        const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + "A-COVER-KEPT-IN-THE-ROW";
        const fs::path older = root / "OLDERSTICK.zip";
        writeDatabaseArtworkBackup(older, "Contents/Older/song.mp3", "551c96558e2eb05ea31f3735b129f242b720c15", png);
        BackupArtworkLookup lookup({older});
        assert(lookup.findForTrack("Contents/Older/song.mp3") == png);
        assert(lookup.findForTrack("Contents/Older/other.mp3").empty());
        std::cout << "case 4 (a backup of a library that keeps covers in the database gives them back) OK\n";
    }

    // 5. Each backup's database is extracted once however many tracks are
    //    asked for, one at a time, piece by piece, under the app data
    //    directory and not in the temporary folder (#228). The covers an
    //    older library keeps in its rows are still there afterwards.
    {
        constexpr std::size_t Padding = 3u << 20;
        writeLibraryBackup(root / "A.zip", {{"Contents/both.mp3", jpeg("FROM-A")}, {"Contents/a.mp3", jpeg("A")}}, Padding);
        writeLibraryBackup(root / "B.zip", {{"Contents/both.mp3", jpeg("FROM-B")}, {"Contents/b.mp3", jpeg("B")}}, Padding);
        writeLibraryBackup(root / "C.zip", {{"Contents/c.mp3", jpeg("C")}, {"Contents/noart.mp3", ""}}, Padding,
                           false, Compression::Deflate);
        int mostOnDisk = 0;
        ExtractWatch watch([&](const RescueExtractStep &step) {
            mostOnDisk = std::max(mostOnDisk, extractsOnDisk());
            assert(step.file.parent_path().parent_path() == rescueFolder());
            assert(entriesIn(temp) == 0 && "nothing goes to the system temporary folder");
        });
        {
            BackupArtworkLookup lookup({root / "A.zip", root / "B.zip", root / "C.zip", archive});
            assert(lookup.findForTrack("Contents/a.mp3") == jpeg("A"));
            assert(watch.completed.size() == 1 && "a backup is not read before it is needed");
            for (int round = 0; round < 2; ++round) {
                for (int i = 0; i < 50; ++i) {
                    assert(lookup.findForTrack("Contents/unknown" + std::to_string(i) + ".mp3").empty());
                }
                assert(lookup.findForTrack("Contents/both.mp3") == jpeg("FROM-A") && "the first backup's answer");
                assert(lookup.findForTrack("Contents/b.mp3") == jpeg("B"));
                assert(lookup.findForTrack("Contents/c.mp3") == jpeg("C"));
                assert(lookup.findForTrack("Contents/noart.mp3").empty());
                assert(lookup.findForTrack("Contents/Artist/Album/song.mp3") == image);
            }
            assert((watch.completed == std::map<std::string, int>{{"A.zip", 1}, {"B.zip", 1}, {"C.zip", 1}, {"OLDSTICK.zip", 1}}));
            assert(mostOnDisk == 1);
            assert(watch.largestPiece <= (1u << 20) && "streamed, never held whole");
            assert(extractsOnDisk() == 0);
            assert(lookup.notSearched().empty());
        }
        assert(entriesIn(rescueFolder()) == 0);
        std::cout << "case 5 (each database extracted once, one at a time, streamed, never to temp) OK\n";
    }

    // 6. An extract cut off by a damaged archive: tried once, nothing left
    //    of it, said so, and the other backups still answer.
    {
        const fs::path damaged = root / "DAMAGED.zip";
        writeLibraryBackup(damaged, {{"Contents/a.mp3", jpeg("DAMAGED")}}, 3u << 20, false, Compression::Deflate);
        {
            std::fstream file(damaged, std::ios::binary | std::ios::in | std::ios::out);
            file.seekp(2 << 20);
            file << std::string(1 << 19, '\xff');
        }
        ExtractWatch watch;
        BackupArtworkLookup lookup({damaged, root / "A.zip"});
        assert(lookup.findForTrack("Contents/a.mp3") == jpeg("A"));
        const int pieces = watch.pieces;
        assert(watch.completed.count("DAMAGED.zip") == 0 && pieces > 4 && "cut off part way");
        assert(lookup.findForTrack("Contents/unknown.mp3").empty());
        assert(watch.pieces == pieces && "not tried again for the next track");
        assert(lookup.notSearched().size() == 1 && lookup.notSearched().count("DAMAGED.zip") == 1);
        assert(extractsOnDisk() == 0);
        std::cout << "case 6 (an extract cut off part way is said, and leaves nothing) OK\n";
    }

    // 7. Extracts that cannot be written: a file where the folder should
    //    be, and a write that fails part way.
    {
        fs::remove_all(rescueFolder());
        writeFile(rescueFolder(), "in the way");
        {
            BackupArtworkLookup lookup({root / "A.zip"});
            assert(lookup.findForTrack("Contents/a.mp3").empty());
            assert(lookup.notSearched().count("A.zip") == 1 && "not the same as no backup having it");
        }
        fs::remove(rescueFolder());
#if !defined(_WIN32)
        // No file of this process may grow past 1.5 MB: the second of the
        // four pieces fails.
        std::signal(SIGXFSZ, SIG_IGN);
        rlimit before{};
        assert(getrlimit(RLIMIT_FSIZE, &before) == 0);
        rlimit small = before;
        small.rlim_cur = 3u << 19;
        assert(setrlimit(RLIMIT_FSIZE, &small) == 0);
        {
            ExtractWatch watch;
            BackupArtworkLookup lookup({root / "A.zip"});
            assert(lookup.findForTrack("Contents/a.mp3").empty());
            assert(watch.pieces == 2 && "stops at the first failed write");
            assert(lookup.notSearched().count("A.zip") == 1);
            assert(extractsOnDisk() == 0);
        }
        assert(setrlimit(RLIMIT_FSIZE, &before) == 0);
#endif
        std::cout << "case 7 (an extract that cannot be written is said, and stops at once) OK\n";
    }

    // 8. The free space is checked before anything is written: room for the
    //    database and an index as large, and a margin. Space that cannot be measured stops nothing.
    {
        using seabass::infrastructure::backup::SpaceFigures;
        using seabass::infrastructure::backup::spaceMeterForTesting;
        PosixArchiveFile file(root / "A.zip", PosixArchiveFile::OpenMode::ReadOnly);
        const Zip64Reader reader = Zip64Reader::open(file);
        const std::uint64_t size = reader.entries().at(*reader.findEntry("Engine Library/Database2/m.db")).size;
        const auto piecesWith = [&](std::optional<std::uint64_t> free, std::string &problem) {
            spaceMeterForTesting() = [free](const fs::path &, std::error_code &ec) -> std::optional<SpaceFigures> {
                if (!free) {
                    ec = std::make_error_code(std::errc::io_error);
                    return std::nullopt;
                }
                return SpaceFigures{free, false, std::nullopt};
            };
            ExtractWatch watch;
            BackupArtworkLookup lookup({root / "A.zip"});
            // Its own statement: the two sides of == may be evaluated in
            // either order, and MSVC reads the count before the search.
            const bool found = !lookup.findForTrack("Contents/a.mp3").empty();
            assert(found == (watch.pieces > 0));
            problem = lookup.notSearched().empty() ? std::string() : lookup.notSearched().at("A.zip");
            spaceMeterForTesting() = {};
            return watch.pieces;
        };
        std::string problem;
        const std::uint64_t needed = 2 * size + RescueSpaceMargin;
        assert(piecesWith(needed - 1, problem) == 0);
        assert(problem.find("not enough free space") != std::string::npos);
        assert(piecesWith(needed, problem) > 0 && problem.empty());
        assert(piecesWith(std::nullopt, problem) > 0 && problem.empty());
        std::cout << "case 8 (no extract is begun without room for it) OK\n";
    }

    // 9. A WAL-mode database: SQLite makes a -wal and a -shm beside it,
    //    and they go with it.
    {
        writeLibraryBackup(root / "WAL.zip", {{"Contents/wal.mp3", jpeg("WAL")}}, 0, true);
        BackupArtworkLookup lookup({root / "WAL.zip"});
        assert(lookup.findForTrack("Contents/wal.mp3") == jpeg("WAL"));
        assert(entriesIn(rescueFolder()) == 1 && "the lookup's index alone");
        for (const auto &entry : fs::recursive_directory_iterator(rescueFolder())) {
            const std::string name = seabass::pathToUtf8(entry.path().filename());
            assert(!name.ends_with("-wal") && !name.ends_with("-shm"));
        }
        std::cout << "case 9 (a WAL-mode database leaves no -wal or -shm) OK\n";
    }

    // 10. Two lookups at once: the second runs whole while the first has
    //     its extract on disk.
    {
        bool inside = false;
        std::string second;
        ExtractWatch watch([&](const RescueExtractStep &step) {
            if (step.complete && !inside) {
                inside = true;
                BackupArtworkLookup other({root / "B.zip"});
                second = other.findForTrack("Contents/b.mp3");
            }
        });
        BackupArtworkLookup lookup({root / "A.zip"});
        assert(lookup.findForTrack("Contents/a.mp3") == jpeg("A"));
        assert(second == jpeg("B"));
        assert(lookup.notSearched().empty());
        std::cout << "case 10 (two lookups at once keep out of each other's way) OK\n";
    }

    // 11. The startup sweep takes the folders of processes that are gone,
    //     and nothing else. One that cannot be removed does not keep the
    //     rest: here the remover takes empty folders only, and one has a
    //     file in it.
    {
        fs::remove_all(rescueFolder());
        const std::string live = "rescue-" + std::to_string(seabass::infrastructure::system::currentPid()) + "-"
            + std::to_string(seabass::infrastructure::system::currentProcessStartId()) + "-0";
        const std::vector<std::string> kept = {live, "rescue-999999999-1", "rescue-999999999-1-1.txt", "999999999-1-1", "notes"};
        for (const std::string &folder : kept) {
            fs::create_directories(rescueFolder() / folder);
        }
        // Stuck ones first and last, whichever way the folder is listed.
        writeFile(rescueFolder() / "rescue-999999999-1-0" / "m.db", "stuck");
        for (int i = 1; i < 40; ++i) {
            fs::create_directories(rescueFolder() / ("rescue-999999999-1-" + std::to_string(i)));
        }
        writeFile(rescueFolder() / "rescue-999999999-1-40" / "m.db", "stuck");
        int asked = 0;
        sweepStaleRescueFolders([&](const fs::path &, std::error_code &) {
            ++asked;
            throw fs::filesystem_error("stuck", std::make_error_code(std::errc::io_error));
        });
        assert(asked == 41 && "a remover that throws is survived, each time");
        sweepStaleRescueFolders([](const fs::path &path, std::error_code &ec) { fs::remove(path, ec); });
        assert(entriesIn(rescueFolder()) == kept.size() + 2);
        sweepStaleRescueFolders();
        assert(entriesIn(rescueFolder()) == kept.size());
        for (const std::string &folder : kept) {
            assert(fs::exists(rescueFolder() / folder));
        }
        fs::remove_all(rescueFolder());
        sweepStaleRescueFolders();  // nothing there: nothing to do
        std::cout << "case 11 (the sweep takes dead processes' folders only, past a stuck one) OK\n";
    }

    // 12. What counts as a stick backup that could not be searched: one
    //     with its end torn off, or damaged, but no other file in the folder.
    {
        const fs::path folder = root / "backups";
        fs::create_directories(folder);
        const auto cutShort = [&](const fs::path &from, const char *to) {
            fs::copy_file(from, folder / to);
            fs::resize_file(folder / to, fs::file_size(folder / to) / 2);
        };
        // An ordinary zip: one stored, empty file "a", as zip writes it.
        std::string local("PK\x03\x04\x0a\0\0\0\0\0\0\0\x21\x50", 14);
        local += std::string(12, '\0') + std::string("\1\0\0\0a", 5);
        std::string central("PK\x01\x02\x1e\x03\x0a\0\0\0\0\0\0\0\x21\x50", 16);
        central += std::string(12, '\0') + std::string("\1\0", 2) + std::string(16, '\0') + "a";
        std::string end("PK\x05\x06\0\0\0\0\1\0\1\0", 12);
        end += std::string(1, static_cast<char>(central.size())) + std::string(3, '\0')
            + std::string(1, static_cast<char>(local.size())) + std::string(5, '\0');
        assert(local.size() == 31 && central.size() == 47 && end.size() == 22);
        writeFile(folder / "ordinary.zip", local + central + end);
        writeFile(folder / "ordinary-torn.zip", local + central);
        writeFile(folder / "empty.zip", "");
        writeFile(folder / "text.zip", "this is not a zip file at all, only some text");
        writeFile(folder / "._STICK.zip", std::string("\0\5\x16\7\0\2\0\0Mac OS X", 16) + std::string(4080, '\0'));
        assert(seabass::gui::stickBackupArchives(seabass::pathToUtf8(folder)).size() == 4 && "no ._ file");
        {
            BackupArtworkLookup lookup({folder / "ordinary.zip", folder / "ordinary-torn.zip", folder / "empty.zip",
                                        folder / "text.zip", folder / "._STICK.zip"});
            assert(lookup.find(name).empty() && lookup.findForTrack("Contents/a.mp3").empty());
            assert(lookup.notSearched().empty() && "none of these is a stick backup");
        }
        cutShort(root / "A.zip", "TORN.zip");
        cutShort(root / "C.zip", "TORN-DEFLATED.zip");
        {
            // A real backup begins with the stick's first folder.
            PosixArchiveFile file(folder / "TORN-FOLDER.zip", PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer(file, {}).addDirectory("Contents/", 1'700'000'000);
        }
        // Its first bytes gone and its database unreadable, its manifest whole.
        fs::copy_file(root / "A.zip", folder / "HEADLESS.zip");
        {
            std::fstream file(folder / "HEADLESS.zip", std::ios::binary | std::ios::in | std::ios::out);
            file << std::string(4096, '\0');
        }
        BackupArtworkLookup lookup(seabass::gui::stickBackupArchives(seabass::pathToUtf8(folder)));
        assert(lookup.findForTrack("Contents/a.mp3").empty());
        std::string said;
        for (const auto &[backup, reason] : lookup.notSearched()) {
            said += backup + " ";
        }
        assert(said == "HEADLESS.zip TORN-DEFLATED.zip TORN-FOLDER.zip TORN.zip ");
        std::cout << "case 12 (a torn backup is said, a stray zip is not) OK\n";
    }

    // 13. A damaged cover in the newest backup is "not in this backup":
    //     the search goes on and the older backup's good copy is used,
    //     and the newest one is not reported as not searched (#293).
    {
        const fs::path newest = root / "NEWEST.zip";
        writeBackup(newest, name, jpeg("A-DAMAGED-COVER"), "Contents/Artist/Album/song.mp3", hash);
        {
            // One byte inside the artwork entry's stored data changes.
            PosixArchiveFile readFile(newest, PosixArchiveFile::OpenMode::ReadOnly);
            const Zip64Reader reader = Zip64Reader::open(readFile);
            const auto victim = *reader.findEntry("Engine Library/Artwork/" + name + ".jpg");
            const std::uint64_t at = reader.dataOffset(victim) + 5;
            std::fstream file(newest, std::ios::binary | std::ios::in | std::ios::out);
            file.seekg(static_cast<std::streamoff>(at));
            char byte = 0;
            file.read(&byte, 1);
            byte = static_cast<char>(byte ^ 0x01);
            file.seekp(static_cast<std::streamoff>(at));
            file.write(&byte, 1);
        }
        const fs::path older = root / "OLDERSTICK2.zip";
        writeBackup(older, name, image, "Contents/Artist/Album/song.mp3", hash);
        BackupArtworkLookup lookup({newest, older});
        assert(lookup.find(name) == image && "the older backup's good copy is used");
        assert(lookup.notSearched().empty() && "a damaged cover is not a backup that could not be searched");
        std::cout << "case 13 (a damaged cover in the newest backup falls through to the older one) OK\n";
    }

    assert(entriesIn(temp) == 0);
    fs::remove_all(root);
    std::cout << "backup_artwork_lookup_test: all cases passed\n";
    return 0;
}
