// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What seabass-cli does when it cannot finish what it writes (#472): every
// file of the libraries goes back to what it was, and it does not start
// without the room for that.
//
//   cli_put_back_test <tests/fixtures> <case>
//
// One case a run, one command a case (a program makes one application
// object). Always on a copy, with --rekordbox and --engine naming it; it
// refuses to run where a command could look for a real stick.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/save_room.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

#include "fixture_copy.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"
// After the rest: sqlcipher_dyn.hpp has constants sqlite3.h would replace.
#include "engine_rates_fixture.hpp"
#include "moved_grid_fixture.hpp"
#include "unread_engine_playlists_fixture.hpp"

int seabassCliMain(int argc, char **argv);

using namespace seabass;
namespace fs = std::filesystem;
namespace backup = infrastructure::backup;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

fs::path fixtures;
constexpr std::uint64_t Kib = 1024;
constexpr std::uint64_t Mib = 1024 * Kib;

std::string bytesIn(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool isUnder(const fs::path &path, const fs::path &folder)
{
    return application::pathIsAtOrUnder(pathToUtf8(path), pathToUtf8(folder));
}

std::uint64_t usedBytes(const fs::path &root)
{
    std::uint64_t used = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        const std::uintmax_t size = it->is_regular_file(entryEc) ? it->file_size(entryEc) : 0;
        used += entryEc ? 0 : static_cast<std::uint64_t>(size);
    }
    return used;
}

struct Stick
{
    fs::path root;
    fs::path pioneer = root / "PIONEER";
    fs::path engine = root / "Engine Library";
    std::string mdb = pathToUtf8(engine / "Database2" / "m.db");
    // What the made-up stick holds at most.
    std::atomic<std::uint64_t> capacity{std::uint64_t{1} << 40};

    explicit Stick(const std::string &name = "stick") : root(testing::scratchRoot() / name) {}
    ~Stick()
    {
        backup::spaceMeterForTesting() = {};
        infrastructure::setDurableStepFailureForTests({});
        infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void bothLibraries()
    {
        std::error_code ec;
        testing::copyPioneerFixture(fixtures / "anonymized_library" / "rekordbox", pioneer, ec);
        check(!ec, "the rekordbox side copies: " + ec.message());
        fs::copy(fixtures / "anonymized_library" / "engine", engine, fs::copy_options::recursive, ec);
        check(!ec, "the Engine side copies: " + ec.message());
    }

    // Eleven songs in both libraries, five of them analysed by a player: rows
    // 5, 12, 13, 14 and 15 of Engine.
    void testshark()
    {
        std::error_code ec;
        fs::copy(fixtures / "testshark_t73" / "stick", root, fs::copy_options::recursive, ec);
        check(!ec, "the stick copies: " + ec.message());
        fs::create_directories(engine / "Database2", ec);
        fs::copy_file(fixtures / "testshark_t73" / "engine" / "m-after-R1b.db", pathFromUtf8(mdb), ec);
        check(!ec, "the Engine library copies: " + ec.message());
    }

    // Three copies of one song, all of the same bytes so that no decoder is
    // needed to line them up; the first has a cue.
    void threeCopies()
    {
        std::error_code ec;
        fs::create_directories(root, ec);
        fs::copy(fixtures / "duplicate_engine_library", engine, fs::copy_options::recursive, ec);
        check(!ec, "the Engine library copies: " + ec.message());
        engineSql("CREATE TEMP TABLE third AS SELECT * FROM Track WHERE id = 2;"
                  "UPDATE third SET id = NULL, path = '../folderC/Duplicate Song.mp3', originTrackId = NULL,"
                  " originDatabaseUuid = NULL;"
                  "INSERT INTO Track SELECT * FROM third;"
                  "DROP TABLE third;");
        testing::giveRowsASampleRate(engine);
        for (const char *folder : {"folderA", "folderB", "folderC"}) {
            testing::writeFileAtRate(root / folder / "Duplicate Song.mp3", 44100);
        }
    }

    // Two copies of one song in rekordbox, of the same bytes too; the first
    // has cues, the second none and a row in OneLibrary.
    void rekordboxCopies()
    {
        namespace rb = infrastructure::rekordbox;
        std::error_code ec;
        fs::create_directories(root, ec);
        for (const char *folder : {"PIONEER", "Contents"}) {
            fs::copy(fixtures / "cue-offsets" / "stick" / folder, root / folder, fs::copy_options::recursive, ec);
            check(!ec, std::string(folder) + " copies: " + ec.message());
        }
        const std::string stick = pathToUtf8(root);
        const auto song = testing::deviceLibraryRowWithCues(stick, "102");
        if (!song || song->cues.empty() || song->analysisFile.empty()) {
            return check(false, "the fixture's row 102 has cues");
        }
        std::string oneLibraryRow;
        for (const domain::Track &row :
             infrastructure::onelibrary::OneLibraryReader(stick + "/PIONEER", infrastructure::ReadFor::Writing).readTracks()) {
            if (application::normalizedPathKey(row.filePath) == application::normalizedPathKey(song->filePath)) {
                oneLibraryRow = row.sourceId;
            }
        }
        const fs::path audio = pathFromUtf8(song->filePath);
        const fs::path analysis = (root / pathFromUtf8(song->analysisFile.substr(1))).parent_path();
        std::string path;
        std::string analysisFile;
        rb::PdbRowWriter rows(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        for (const std::string number : {"1", "2"}) {
            const fs::path copy = audio.parent_path() / ("copy " + number) / audio.filename();
            const fs::path analysisOfCopy = pioneer / "USBANLZ" / "P0DP" / ("0000D0P" + number);
            fs::create_directories(copy.parent_path());
            fs::copy_file(audio, copy);
            fs::create_directories(analysisOfCopy);
            fs::copy(analysis, analysisOfCopy, ec);
            check(!ec, "the analysis files of 102 copy: " + ec.message());
            path = "/" + pathToGenericUtf8(copy.lexically_relative(root));
            analysisFile = "/" + pathToGenericUtf8((analysisOfCopy / "ANLZ0000.DAT").lexically_relative(root));
            rb::PdbRowWriter::NewTrack row;
            row.pathOnStick = path;
            row.title = "A Copied Song";
            row.artist = "An Artist";
            row.analyzePath = analysisFile;
            row.durationSeconds = 60;
            row.sampleRateHz = 44100;
            row.date = "2026-12-26";
            rows.addTrack(row);
        }
        check(rows.commit(), "rekordbox takes the two copies");
        rb::RekordboxCueWriter(pathToUtf8(pioneer)).writeCuesToAnalysisFile(analysisFile, {});
        const std::string copied = testing::copyOneLibraryRow(stick, oneLibraryRow);
        testing::execOnOneLibrary(stick, "UPDATE content SET path = '" + path + "', analysisDataFilePath = '" + analysisFile
                                             + "' WHERE content_id = " + copied);
        testing::execOnOneLibrary(stick, "DELETE FROM cue WHERE content_id = " + copied);
    }

    void engineSql(const std::string &sql) const
    {
        sqlite3 *db = nullptr;
        char *message = nullptr;
        const bool ok = sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
            && sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
        check(ok, "m.db takes: " + sql + ": " + (message ? message : ""));
        sqlite3_free(message);
        sqlite3_close(db);
    }
    void engineRefusesTrack(int id) const
    {
        engineSql("CREATE TRIGGER seabass_test_refuse BEFORE UPDATE ON PerformanceData WHEN NEW.trackId = "
                  + std::to_string(id) + " BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
    }

    void leave(std::uint64_t bytes)
    {
        capacity = usedBytes(root) + bytes;
        useMeter();
    }
    // `bytes` with the backup of the command there, whatever that takes, and
    // before anything is written.
    void leaveBesideBackup(std::uint64_t bytes)
    {
        useMeter([this, bytes] {
            if (!records().empty() && !fs::exists(backup::interruptedSaveNote(backups()))) {
                capacity = usedBytes(root) + bytes;
            }
        });
    }
    void useMeter(const std::function<void()> &first = {})
    {
        backup::spaceMeterForTesting() = [this, first](const fs::path &path, std::error_code &) {
            if (first) {
                first();
            }
            const std::uint64_t used = usedBytes(root);
            backup::SpaceFigures figures;
            figures.filesystemBytes = !isUnder(path, root) ? std::uint64_t{1} << 40
                : used >= capacity                         ? 0
                                                           : capacity - used;
            return std::optional<backup::SpaceFigures>(figures);
        };
    }

    std::string backups() const { return backup::backupDirForStickRoot(pathToUtf8(root)); }
    std::set<std::string> records() const
    {
        std::set<std::string> ids;
        std::error_code ec;
        for (fs::directory_iterator it(pathFromUtf8(backups()), ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_directory()) {
                ids.insert(pathToUtf8(it->path().filename()));
            }
        }
        return ids;
    }

    // Every file but the backups and the log. Not SQLite's -shm nor an empty
    // -wal, which hold nothing.
    std::map<std::string, std::string> contents() const
    {
        const std::string log = pathToGenericUtf8(infrastructure::paths::stickOperationLog(root));
        std::map<std::string, std::string> out;
        for (const auto &entry : fs::recursive_directory_iterator(root)) {
            const std::string path = pathToGenericUtf8(entry.path());
            if (!entry.is_regular_file() || isUnder(entry.path(), pathFromUtf8(backups())) || path == log
                || path.ends_with("-shm") || (path.ends_with("-wal") && entry.file_size() == 0)) {
                continue;
            }
            out[pathToGenericUtf8(entry.path().lexically_relative(root))] = bytesIn(entry.path());
        }
        return out;
    }
};

struct Run
{
    int exitCode = 0;
    std::string said;
};

Run runCli(std::vector<std::string> args)
{
    args.insert(args.begin(), "seabass-cli");
    std::vector<char *> argv;
    for (std::string &arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    std::ostringstream said;
    std::streambuf *const out = std::cout.rdbuf(said.rdbuf());
    std::streambuf *const err = std::cerr.rdbuf(said.rdbuf());
    Run run;
    run.exitCode = seabassCliMain(static_cast<int>(args.size()), argv.data());
    std::cout.rdbuf(out);
    std::cerr.rdbuf(err);
    run.said = said.str();
    // The end of it, for a check that fails.
    std::cout << "exit code " << run.exitCode << ", and at the end:\n"
              << run.said.substr(run.said.size() - std::min<std::size_t>(run.said.size(), 1500)) << "\n";
    return run;
}

// rekordbox on one stick, Engine on another.
Run runCli(const Stick &rekordbox, const Stick &engine, std::vector<std::string> args)
{
    args.insert(args.end(), {"--rekordbox", pathToUtf8(rekordbox.pioneer), "--engine", pathToUtf8(engine.engine)});
    return runCli(std::move(args));
}

Run runCli(const Stick &stick, std::vector<std::string> args, bool rekordbox = true)
{
    if (rekordbox) {
        return runCli(stick, stick, std::move(args));
    }
    args.insert(args.end(), {"--engine", pathToUtf8(stick.engine)});
    return runCli(std::move(args));
}

void sameContents(const Stick &stick, const std::map<std::string, std::string> &before, const std::string &what)
{
    const auto after = stick.contents();
    int told = 0;
    for (const auto &[file, bytes] : before) {
        const auto now = after.find(file);
        if ((now == after.end() || now->second != bytes) && ++told <= 5) {
            check(false, what + ": " + file + (now == after.end() ? " is gone" : " is not what it was"));
        }
    }
    for (const auto &[file, bytes] : after) {
        if (!before.contains(file) && ++told <= 5) {
            check(false, what + ": " + file + " is new");
        }
    }
    check(told == 0, what + ": files that differ: " + std::to_string(told));
}

// A command that failed with a write behind it, and is as if it never ran.
void putBack(const Stick &stick, const std::map<std::string, std::string> &before, const Run &run)
{
    check(run.exitCode == 1, "it fails, by its exit code too");
    sameContents(stick, before, "put back");
    check(run.said.find("everything was put back as it was") != std::string::npos, "it says that everything went back");
    check(stick.records().empty(), "no backup is left of what never happened");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "the app is not told of an unfinished save");
}

void refusedForRoom(const Stick &stick, const std::map<std::string, std::string> &before, const Run &run)
{
    check(run.exitCode == 1, "it refuses, by its exit code too");
    sameContents(stick, before, "refused");
    check(run.said.find("there is not enough room on the stick") != std::string::npos
              && run.said.find("Nothing was changed") != std::string::npos,
          "it says why, and that nothing was changed");
    check(stick.records().empty(), "its backup does not stay on a stick without room");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "the app is not told of an unfinished save");
}

const std::vector<std::string> Sync{"sync", "--auto"};
const std::vector<std::string> Consolidate{"scan", "--auto"};
// The stick does not take what is written to it (#542): the backup and the
// note of it stay, whether the command wrote everything or put it back.
void consolidateNotTaken(bool refused)
{
    Stick stick;
    stick.threeCopies();
    if (refused) {
        stick.engineRefusesTrack(3);
    }
    const auto before = stick.contents();
    infrastructure::setFilesystemFlushForTests([](const std::string &, std::error_code &error) {
        error = std::make_error_code(std::errc::io_error);
        return infrastructure::FilesystemFlush::Failed;
    });
    const Run run = runCli(stick, Consolidate, false);
    infrastructure::setFilesystemFlushForTests({});
    check(run.exitCode == 1, "it fails, by its exit code too");
    check((stick.contents() == before) == refused, refused ? "put back" : "written");
    check(run.said.find(infrastructure::StickDidNotTakeEverything) != std::string::npos
              && run.said.find("Undo Last Save") != std::string::npos,
          "it says so, and what to do");
    check(stick.records().size() == 1 && fs::exists(backup::interruptedSaveNote(stick.backups())),
          "the backup stays, and the app is told of it");
    check(run.said.find("before that stay") == std::string::npos, "and does not say of the library in doubt that its cues stay");
}

const std::vector<std::string> CopyGrids{"copy-beatgrids", "--auto"};

void readyToSync(Stick &stick)
{
    stick.bothLibraries();
    testing::giveRowsASampleRate(stick.engine);
}

// Every cue, or those `when` says.
void oneLibraryRefusesCues(const Stick &stick, const std::string &when = {})
{
    for (const std::string on : {"INSERT", "UPDATE"}) {
        testing::execOnOneLibrary(pathToUtf8(stick.root), "CREATE TRIGGER seabass_test_no_" + on + " BEFORE " + on + " ON cue "
                                                              + when + " BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
    }
}

// Engine and DeviceLibrary have their cues when OneLibrary refuses its own.
void syncOneLibraryFails()
{
    Stick stick;
    readyToSync(stick);
    oneLibraryRefusesCues(stick);
    const auto before = stick.contents();
    const std::string engineBefore = bytesIn(pathFromUtf8(stick.mdb));
    int written = 0;
    bool engineWritten = false;
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) {
        ++written;
        engineWritten = engineWritten || bytesIn(pathFromUtf8(stick.mdb)) != engineBefore;
    });
    const Run run = runCli(stick, Sync);
    check(written > 0 && engineWritten, "the other two libraries were written first");
    putBack(stick, before, run);
}

// sync writes OneLibrary in two places: what it wrote to DeviceLibrary goes
// into OneLibrary's copy of it, and a track only OneLibrary lists is written
// by itself. Refuses one of them, so that the other cannot stand in for it.
void syncOneOneLibraryWriteFails(bool ownRow)
{
    Stick stick;
    readyToSync(stick);
    std::string own;
    for (const domain::Track &row :
         infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer), infrastructure::ReadFor::Writing).readTracks()) {
        if (row.filename == "efd3b8.mp3") {
            own += (own.empty() ? "" : ", ") + row.sourceId;
        }
    }
    check(!own.empty(), "the fixture's track that only OneLibrary lists");
    oneLibraryRefusesCues(stick, "WHEN NEW.content_id " + std::string(ownRow ? "IN (" : "NOT IN (") + own + ")");
    const auto before = stick.contents();
    const Run run = runCli(stick, Sync);
    check(run.said.find(ownRow ? "could not write cues to OneLibrary for \"efd3b8.mp3\"" : "could not mirror the cues of \"")
              != std::string::npos,
          "it says what failed");
    putBack(stick, before, run);
}

void syncMirrorFails()
{
    syncOneOneLibraryWriteFails(false);
}

void syncOneLibraryRowFails()
{
    syncOneOneLibraryWriteFails(true);
}

// Engine is written first: when it refuses, the others are not begun.
void syncEngineFails()
{
    Stick stick;
    readyToSync(stick);
    stick.engineSql("CREATE TRIGGER seabass_test_refuse BEFORE UPDATE ON PerformanceData "
                    "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
    const auto before = stick.contents();
    int written = 0;
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) { ++written; });
    const Run run = runCli(stick, Sync);
    check(written == 0, "nothing was written to rekordbox after it");
    putBack(stick, before, run);
}

// The analysis file written as the third one: once (`forGood` false), so that
// the ones before it can go back, or every one from there on.
struct NoMoreAnalysisFiles
{
    explicit NoMoreAnalysisFiles(bool forGood)
    {
        infrastructure::setDurableStepFailureForTests(
            [forGood, written = 0](const std::string &path, infrastructure::DurableStep step) mutable {
                if (step != infrastructure::DurableStep::Write || path.find("USBANLZ") == std::string::npos) {
                    return 0;
                }
                ++written;
                return written == 3 || (forGood && written > 3) ? EIO : 0;
            });
    }
    ~NoMoreAnalysisFiles() { infrastructure::setDurableStepFailureForTests({}); }
};

void syncAnalysisFileFails()
{
    Stick stick;
    readyToSync(stick);
    const auto before = stick.contents();
    Run run;
    {
        const NoMoreAnalysisFiles fails(false);
        run = runCli(stick, Sync);
    }
    putBack(stick, before, run);
}

// The analysis file of the rows named `filename`, in every library
// of PIONEER, and what those rows' cues are in OneLibrary's table.
struct RowsOfFile
{
    std::set<std::string> analysisFiles;
    std::string cueTables;
};

RowsOfFile rowsOf(const Stick &stick, const std::string &filename)
{
    const std::string pioneer = pathToUtf8(stick.pioneer);
    RowsOfFile rows;
    for (const domain::Track &row : infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
        if (row.filename == filename) {
            rows.analysisFiles.insert(row.analysisFile);
        }
    }
    infrastructure::onelibrary::OneLibraryCueWriter tables(pioneer);
    for (const domain::Track &row :
         infrastructure::onelibrary::OneLibraryReader(pioneer, infrastructure::ReadFor::Writing).readTracks()) {
        if (row.filename != filename) {
            continue;
        }
        rows.analysisFiles.insert(row.analysisFile);
        rows.cueTables += "row " + row.sourceId + ":";
        for (const domain::CueTableEntry &entry : tables.cueTableOf(std::stoll(row.sourceId))) {
            rows.cueTables += " " + std::to_string(entry.cue.hotCueNumber) + "@" + std::to_string(entry.cue.positionMs);
        }
        rows.cueTables += "\n";
    }
    return rows;
}

// #160: a fault of one track is that track's alone. A pulled stick left the
// .DAT of two tracks empty, one DeviceLibrary's and one that only OneLibrary
// lists. Their cues read as ever, from the .EXT, so only the write meets it.
void syncDamagedTracks()
{
    Stick stick;
    readyToSync(stick);
    const std::map<std::string, std::string> damaged{{"4f0b5d.mp3", "rekordbox"}, {"efd3b8.mp3", "OneLibrary"}};
    std::map<std::string, RowsOfFile> rowsBefore;
    for (const auto &[filename, library] : damaged) {
        const RowsOfFile rows = rowsOf(stick, filename);
        check(rows.analysisFiles.size() == 1 && !rows.analysisFiles.begin()->empty(),
              filename + " has one analysis file");
        if (failures != 0) {
            return;
        }
        // Replaced, not emptied: it is a hard link to the fixture's own.
        const fs::path dat = stick.root / pathFromUtf8(rows.analysisFiles.begin()->substr(1));
        check(fs::remove(dat), "its .DAT was there");
        std::ofstream(dat, std::ios::binary).close();
        rowsBefore[filename] = rows;
    }
    const auto before = stick.contents();
    const std::string engineBefore = bytesIn(pathFromUtf8(stick.mdb));
    std::set<std::string> writtenRows;
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting(
        [&](const std::string &file) { writtenRows.insert(file); });
    const Run run = runCli(stick, Sync);
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting({});

    check(run.exitCode == 0, "the sync goes through");
    check(run.said.find("error:") == std::string::npos && run.said.find("put back") == std::string::npos,
          "and nothing went back");
    check(!writtenRows.empty() && bytesIn(pathFromUtf8(stick.mdb)) != engineBefore, "the other tracks were written");
    check(run.said.find("synced 0 track(s) to rekordbox") == std::string::npos, "and are counted");
    check(run.said.find("synced 0 track(s) to OneLibrary") != std::string::npos, "the one left alone is not");
    check(run.said.find("left 2 track(s) alone: their analysis file for cue points is damaged or empty")
              != std::string::npos,
          "the summary counts the two left alone");
    const auto after = stick.contents();
    for (const auto &[filename, library] : damaged) {
        check(run.said.find("left \"" + filename + "\" alone on " + library
                            + ": its analysis file for cue points is damaged or empty")
                  != std::string::npos,
              filename + " is named, with the reason");
        // The .DAT, the .EXT and the .2EX.
        const std::string folder =
            pathToGenericUtf8(pathFromUtf8(rowsBefore[filename].analysisFiles.begin()->substr(1)).parent_path()) + "/";
        int files = 0;
        for (const auto &[file, bytes] : before) {
            if (file.starts_with(folder)) {
                ++files;
                const auto now = after.find(file);
                check(now != after.end() && now->second == bytes, file + " is what it was");
            }
        }
        check(files >= 2, folder + " holds the .DAT and the .EXT");
        check(rowsOf(stick, filename).cueTables == rowsBefore[filename].cueTables,
              filename + " has the cues in OneLibrary's table that it had");
    }
    check(stick.records().size() == 1, "the backup stays, for Undo Last Save");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "the app is not told of an unfinished save");
}

// Engine's rows damaged after they were read (a damaged row that is read is
// left out of the proposal), so that only the write meets it: the rows are
// left alone, and the other libraries written.
void syncDamagedEngineRows()
{
    Stick stick;
    readyToSync(stick);
    // A stream cut short.
    const std::string damaged = "X'00000080789c'";
    const std::string note = pathToUtf8(backup::interruptedSaveNote(stick.backups()).filename());
    bool done = false;
    infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
        if (!done && path.find(note) != std::string::npos) {
            done = true;
            stick.engineSql("UPDATE PerformanceData SET quickCues = " + damaged + ";");
        }
        return 0;
    });
    const Run run = runCli(stick, Sync);
    infrastructure::setDurableStepFailureForTests({});
    check(done, "the rows were damaged before the first write");
    check(run.exitCode == 0, "the sync goes through");
    check(run.said.find("synced 0 track(s) to Engine") != std::string::npos, "no Engine row is counted as synced");
    check(run.said.find("alone on Engine DJ: ") != std::string::npos
              && run.said.find("has a damaged quickCues blob") != std::string::npos,
          "the rows are named, with the reason");
    check(run.said.find("alone: their row in Engine's library is damaged") != std::string::npos, "the summary counts them");
    check(run.said.find("synced 8 track(s) to rekordbox") != std::string::npos
              && run.said.find("synced 1 track(s) to OneLibrary") != std::string::npos,
          "the other libraries are written");
    // Fails when a row's cues are not the damaged ones any more.
    stick.engineSql("CREATE TEMP TABLE untouched (yes CHECK (yes));"
                    "INSERT INTO untouched SELECT quickCues = " + damaged + " FROM PerformanceData;");
}

// Nor can it be put back: the backup stays, and the app's note names it.
void syncPutBackFails()
{
    Stick stick;
    readyToSync(stick);
    const auto before = stick.contents();
    Run run;
    {
        const NoMoreAnalysisFiles fails(true);
        run = runCli(stick, Sync);
    }
    check(run.exitCode == 1, "it fails, by its exit code too");
    check(stick.contents() != before, "the stick is half written, or this case shows nothing");
    const auto note = backup::readInterruptedSaveNote(stick.backups());
    const std::set<std::string> noted(note.ids.begin(), note.ids.end());
    check(!note.ids.empty() && noted == stick.records(), "the note the app reads names the backup");
    check(run.said.find("Undo Last Save") != std::string::npos, "it says what to do");
    for (const std::string &id : note.ids) {
        check(run.said.find(id) != std::string::npos, "it says where the backup is");
    }
    // What the app's Undo Last Save does with that note.
    backup::FilesystemBackupStore store(stick.backups(), pathToUtf8(stick.root));
    store.holdRootAsGiven();
    for (auto id = note.ids.rbegin(); id != note.ids.rend(); ++id) {
        check(store.restore(*id), "the app can put it back later: " + store.lastRestoreError());
    }
    sameContents(stick, before, "put back later");
}

bool saysOf(const Run &run, const std::string &before, const Stick &stick, const std::string &after)
{
    return run.said.find(before + pathToUtf8(stick.root) + after) != std::string::npos;
}

// Over two sticks each text says of which one it speaks.
void syncTwoSticks()
{
    Stick rekordbox("one");
    Stick engine("two");
    readyToSync(rekordbox);
    readyToSync(engine);
    oneLibraryRefusesCues(rekordbox);
    const auto before = rekordbox.contents();
    const auto engineBefore = engine.contents();
    const std::string mdbBefore = bytesIn(pathFromUtf8(engine.mdb));
    bool engineWritten = false;
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting(
        [&](const std::string &) { engineWritten = engineWritten || bytesIn(pathFromUtf8(engine.mdb)) != mdbBefore; });
    const Run run = runCli(rekordbox, engine, Sync);
    check(run.exitCode == 1 && engineWritten, "it fails with both sticks written");
    sameContents(rekordbox, before, "rekordbox's stick");
    sameContents(engine, engineBefore, "Engine's stick");
    for (const Stick *stick : {&rekordbox, &engine}) {
        check(saysOf(run, "Everything on the stick at ", *stick, " is as it was."),
              "it says so of " + pathToUtf8(stick->root));
        check(stick->records().empty() && !fs::exists(backup::interruptedSaveNote(stick->backups())),
              "and nothing is left of it there");
    }
}

void syncTwoSticksOnePutBackFails()
{
    Stick rekordbox("one");
    Stick engine("two");
    readyToSync(rekordbox);
    readyToSync(engine);
    const auto engineBefore = engine.contents();
    Run run;
    {
        const NoMoreAnalysisFiles fails(true);
        run = runCli(rekordbox, engine, Sync);
    }
    check(run.exitCode == 1, "it fails, by its exit code too");
    check(saysOf(run, "Not everything could be put back on the stick at ", rekordbox, ": "), "it says which stick to look after");
    check(saysOf(run, "Everything on the stick at ", engine, " is as it was."), "and which one is as it was");
    sameContents(engine, engineBefore, "Engine's stick");
    check(rekordbox.records().size() == 1 && engine.records().empty(), "the backup stays on the one that needs it");
}

void syncNoRoom()
{
    Stick stick;
    readyToSync(stick);
    const auto before = stick.contents();
    stick.leave(4 * Mib);  // the backup fits, m.db twice does not
    refusedForRoom(stick, before, runCli(stick, Sync));
}

// A save the app did not finish is settled there first.
void syncAfterUnfinishedSave()
{
    Stick stick;
    readyToSync(stick);
    std::error_code ec;
    fs::create_directories(pathFromUtf8(stick.backups()), ec);
    const std::vector<std::string> earlier{"20260101T000000-sync"};
    check(backup::noteSaveInProgress(stick.backups(), earlier), "the note of an unfinished save");
    const auto before = stick.contents();
    const Run run = runCli(stick, Sync);
    check(run.exitCode == 1, "it refuses, by its exit code too");
    sameContents(stick, before, "refused");
    check(run.said.find("did not finish") != std::string::npos && run.said.find("--force") != std::string::npos,
          "it says why, and what to do");
    check(backup::readInterruptedSaveNote(stick.backups()).ids == earlier, "the note stays");
    check(stick.records().empty(), "no backup was made");
}

// The same with --force: written, and the note is the earlier save's again. It
// says that something was written since (#603), in a way a Seabass from before
// passes over: one that knows of no such thing reads the ids alone.
void syncForced()
{
    Stick stick;
    readyToSync(stick);
    std::error_code ec;
    fs::create_directories(pathFromUtf8(stick.backups()), ec);
    const std::vector<std::string> earlier{"20260101T000000-sync"};
    check(backup::noteSaveInProgress(stick.backups(), earlier), "the note of an unfinished save");
    std::vector<std::string> duringTheWrite;
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) {
        duringTheWrite = backup::readInterruptedSaveNote(stick.backups()).ids;
    });
    std::vector<std::string> args = Sync;
    args.push_back("--force");
    const Run run = runCli(stick, args);
    check(run.exitCode == 0, "it goes through");
    check(duringTheWrite.size() == earlier.size() + stick.records().size() && duringTheWrite.front() == earlier.front(),
          "while it writes, the note names its backup after the earlier ones");
    check(backup::readInterruptedSaveNote(stick.backups()).ids == earlier, "afterwards it names the earlier save alone");
    check(backup::readInterruptedSaveNote(stick.backups()).writtenSince, "and says that something was written since");
    check(bytesIn(backup::interruptedSaveNote(stick.backups())) == earlier.front() + "\n\n", "by an empty line, no more");
}

// One that fails and goes back leaves the note as it was, whichever it was.
void syncForcedPutBack()
{
    for (const bool writtenSince : {false, true}) {
        Stick stick;
        readyToSync(stick);
        std::error_code ec;
        fs::create_directories(pathFromUtf8(stick.backups()), ec);
        check(backup::noteSaveInProgress(stick.backups(), {"20260101T000000-sync"}, writtenSince), "the note of an unfinished save");
        const std::string noteBefore = bytesIn(backup::interruptedSaveNote(stick.backups()));
        const auto before = stick.contents();
        std::vector<std::string> args = Sync;
        args.push_back("--force");
        Run run;
        {
            const NoMoreAnalysisFiles fails(false);
            run = runCli(stick, args);
        }
        check(run.exitCode == 1, "it fails, by its exit code too");
        sameContents(stick, before, "put back");
        check(bytesIn(backup::interruptedSaveNote(stick.backups())) == noteBefore, "the note is what it was");
    }
}

void consolidateFails()
{
    Stick stick;
    stick.threeCopies();
    stick.engineRefusesTrack(3);
    const auto before = stick.contents();
    const Run run = runCli(stick, Consolidate, false);
    check(run.said.find("missing on 2 other") != std::string::npos, "two copies were to get the cues");
    putBack(stick, before, run);
}

void consolidateNoRoom()
{
    Stick stick;
    stick.threeCopies();
    const auto before = stick.contents();
    stick.leave(600 * Kib);
    refusedForRoom(stick, before, runCli(stick, Consolidate, false));
}

// With its backup on the stick, a command needs the room to put back, and not
// that of another backup.
void consolidateRoomToTheByte()
{
    Stick stick;
    stick.threeCopies();
    stick.leaveBesideBackup(backup::roomToPutBack({{stick.mdb, false}}));
    const Run run = runCli(stick, Consolidate, false);
    check(run.exitCode == 0 && run.said.find("total onto 2 track(s)") != std::string::npos,
          "it goes through with just the room to put back");
    check(stick.records().size() == 1, "its backup stays, for Undo Last Save");
}

void consolidateOneByteShort()
{
    Stick stick;
    stick.threeCopies();
    // A backup of a size that shows in the figures, which are in 0.1 MB, also packed.
    stick.engineSql("CREATE TABLE seabass_test_large (b BLOB); INSERT INTO seabass_test_large VALUES (randomblob(1048576));");
    const auto before = stick.contents();
    stick.leaveBesideBackup(backup::roomToPutBack({{stick.mdb, false}}) - 1);
    const Run run = runCli(stick, Consolidate, false);
    refusedForRoom(stick, before, run);
    // The backup is gone: its room is free again, and needed again.
    const std::uint64_t log = fs::file_size(infrastructure::paths::stickOperationLog(stick.root));
    const std::uint64_t free = stick.capacity - (usedBytes(stick.root) - log);
    check(run.said.find(backup::roomNeededSentence(free + 1, free)) != std::string::npos,
          "it counts the room of its backup on both sides: " + backup::roomNeededSentence(free + 1, free));
}

// rekordbox and OneLibrary had their cues, and keep them, when Engine's write
// failed or was refused: said so, and not that nothing was changed.
void engineAloneWentBack(const Stick &stick, const std::map<std::string, std::string> &before, const Run &run)
{
    check(run.exitCode == 1, "it fails, by its exit code too");
    check(run.said.find("The cues copied in rekordbox and OneLibrary before that stay.") != std::string::npos,
          "it says what stays");
    check(run.said.find("everything was put back") == std::string::npos
              && run.said.find("Nothing was changed.") == std::string::npos,
          "and does not say that nothing was changed");
    const auto after = stick.contents();
    bool rekordboxChanged = false;
    for (const auto &[file, bytes] : before) {
        const auto now = after.find(file);
        const bool same = now != after.end() && now->second == bytes;
        if (file.starts_with("Engine Library/")) {
            check(same, file + " is what it was");
        }
        rekordboxChanged = rekordboxChanged || (file.starts_with("PIONEER/USBANLZ/") && !same);
    }
    check(rekordboxChanged, "rekordbox has the cues");
    check(stick.records().size() == 1, "the backup of what stays is there, and Engine's is not");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "the app is not told of an unfinished save");
}

void consolidateEngineFailsAfterRekordbox()
{
    Stick stick;
    stick.threeCopies();
    stick.rekordboxCopies();
    stick.engineRefusesTrack(3);
    const auto before = stick.contents();
    const Run run = runCli(stick, Consolidate);
    engineAloneWentBack(stick, before, run);
    check(run.said.find("What was written to Engine DJ was put back.") != std::string::npos, "it says what went back");
}

void consolidateEngineRefusedAfterRekordbox()
{
    Stick stick;
    stick.threeCopies();
    stick.rekordboxCopies();
    const auto before = stick.contents();
    // Full once rekordbox is written.
    infrastructure::rekordbox::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) { stick.leave(600 * Kib); });
    const Run run = runCli(stick, Consolidate);
    engineAloneWentBack(stick, before, run);
    check(run.said.find("there is not enough room on the stick") != std::string::npos
              && run.said.find("Nothing was changed in Engine DJ.") != std::string::npos,
          "it says why, and where nothing was changed");
}

void consolidateTwoSticks()
{
    Stick rekordbox("one");
    Stick engine("two");
    rekordbox.rekordboxCopies();
    engine.threeCopies();
    engine.engineRefusesTrack(3);
    const auto before = engine.contents();
    const Run run = runCli(rekordbox, engine, Consolidate);
    check(run.exitCode == 1, "it fails, by its exit code too");
    check(saysOf(run, "What was written to Engine DJ on the stick at ", engine, " was put back."), "it says what went back");
    check(saysOf(run, "The cues copied in rekordbox and OneLibrary on the stick at ", rekordbox, " before that stay."),
          "and what stays, and where");
    sameContents(engine, before, "Engine's stick");
}

// All grids are in m.db when their record cannot be written: a folder is
// where its temporary file goes.
void copyGridsRecordFails()
{
    Stick stick;
    stick.bothLibraries();
    fs::create_directories(stick.root / "Seabass" / "beat-grids.tsv.tmp-seabass-write" / "in the way");
    const auto before = stick.contents();
    putBack(stick, before, runCli(stick, CopyGrids));
}

// One row of 185: 25, which the player has analysed.
void copyGridsRowFails()
{
    Stick stick;
    stick.bothLibraries();
    stick.engineRefusesTrack(25);
    const auto before = stick.contents();
    putBack(stick, before, runCli(stick, CopyGrids));
}

void copyGridsNoRoom()
{
    Stick stick;
    stick.bothLibraries();
    const auto before = stick.contents();
    stick.leave(4 * Mib);
    refusedForRoom(stick, before, runCli(stick, CopyGrids));
}

void letPlayerAnalyseFails()
{
    Stick stick;
    stick.bothLibraries();
    stick.engineRefusesTrack(25);
    stick.engineSql("CREATE TRIGGER seabass_test_refuse_row BEFORE UPDATE ON Track WHEN NEW.id = 25"
                    " BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
    const auto before = stick.contents();
    putBack(stick, before, runCli(stick, {"copy-beatgrids", "--auto", "--let-player-analyse"}));
}

// #633: a beat grid locked on the player is left alone and counted, and only
// --overwrite-engine-edits includes it; each analysis is kept first.
void letPlayerAnalyseLocked()
{
    Stick stick;
    stick.bothLibraries();
    stick.engineSql("UPDATE Track SET isBeatGridLocked = 1 WHERE id = 25;");
    const auto analysed = [&](const std::string &where) {
        sqlite3 *db = nullptr;
        sqlite3_stmt *stmt = nullptr;
        int n = -1;
        if (sqlite3_open_v2(stick.mdb.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_prepare_v2(db, ("SELECT count(*) FROM Track WHERE isAnalyzed = 1 AND " + where).c_str(), -1, &stmt,
                                  nullptr)
                == SQLITE_OK
            && sqlite3_step(stmt) == SQLITE_ROW) {
            n = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return n;
    };
    const auto kept = [&] {
        int n = 0;
        for (const auto &[file, bytes] : stick.contents()) {
            n += file.find("Seabass/engine-analysis/") != std::string::npos ? 1 : 0;
        }
        return n;
    };
    const int before = analysed("1 = 1");
    const Run run = runCli(stick, {"copy-beatgrids", "--auto", "--let-player-analyse"});
    const int marked = before - analysed("1 = 1");
    check(run.exitCode == 0 && marked > 0, "the other tracks are marked");
    check(analysed("id = 25") == 1, "the locked one is left alone");
    check(run.said.find("left alone, beat grid locked, moved or unreadable: 1") != std::string::npos
              && run.said.find("its beat grid is locked on the player") != std::string::npos
              && run.said.find("give --overwrite-engine-edits") != std::string::npos,
          "counted, with why and what to do");
    check(kept() == marked, "every marked track's analysis is kept: " + std::to_string(kept()) + " of " + std::to_string(marked));
    const Run included = runCli(stick, {"copy-beatgrids", "--auto", "--let-player-analyse", "--overwrite-engine-edits"});
    check(included.exitCode == 0 && analysed("id = 25") == 0, "asked for, it is marked too");
    check(included.said.find("beat grid locked, moved or unreadable, included: 1") != std::string::npos, "and counted");
    check(kept() == marked + 1, "its analysis kept first");
}

// #633: analysis copied, the grid of N1 (row 13) moved on the player, then a
// copy that leaves that grid and writes only N1's waveform. Analysed again
// and restored, N1 has the grid the DJ moved.
void letPlayerAnalyseMovedThenWaveform()
{
    Stick stick;
    stick.testshark();
    const std::vector<std::string> copy{"copy-beatgrids", "--auto", "--waveforms", "--overwrite-player-waveforms"};
    check(runCli(stick, copy).exitCode == 0, "the analysis is copied");
    testing::moveGridOnPlayer(stick.engine, 13, 4000.0);
    const double moved = testing::gridStartOf(stick.engine, 13);
    check(testing::removeOverviewFile(stick.engine, 13), "N1 had its overview file from the copy");
    const Run again = runCli(stick, copy);
    check(again.exitCode == 0 && again.said.find("waveforms written:              1") != std::string::npos,
          "only N1's waveform is written");
    check(testing::gridStartOf(stick.engine, 13) == moved, "its moved grid is left");
    // As an older Seabass recorded it: Restore leaves N1, and says so.
    check(testing::forgetMovedGridInKept(stick.root, "Contents/Seabass Test/T73/T73-N1-click-48k-120bpm.flac"),
          "N1's analysis is kept");
    const Run left = runCli(stick, {"copy-beatgrids", "--dry-run", "--restore-engine-analysis"});
    check(left.exitCode == 0 && left.said.find("changed on the player since:    1") != std::string::npos
              && left.said.find("was changed on the player since Seabass wrote it") != std::string::npos,
          "a restore leaves the moved grid, saying why");
    const Run marked =
        runCli(stick, {"copy-beatgrids", "--auto", "--let-player-analyse", "--overwrite-engine-edits"});
    check(marked.exitCode == 0 && marked.said.find("beat grid locked, moved or unreadable, included: 1") != std::string::npos
              && marked.said.find("not kept:") == std::string::npos,
          "marked for the player, and nothing of it said not to be kept");
    check(runCli(stick, {"copy-beatgrids", "--auto", "--restore-engine-analysis"}).exitCode == 0, "put back");
    const double back = testing::gridStartOf(stick.engine, 13);
    check(back == moved, "the grid the DJ moved is back: " + std::to_string(back) + ", was " + std::to_string(moved));
}

// #626: after the check and before the first write, rows 13 and 14 become each other's song (the
// library written anew). Neither is marked, the three others are.
void letPlayerAnalyseRowsSwapped()
{
    Stick stick;
    stick.testshark();
    const auto keptFiles = [&] {
        int n = 0;
        for (const auto &[file, bytes] : stick.contents()) {
            n += file.find("Seabass/engine-analysis/") != std::string::npos ? 1 : 0;
        }
        return n;
    };
    // Asked for the room of the backup: the check is done by then, and the
    // writer has not opened the library yet.
    bool swapped = false;
    stick.useMeter([&] {
        if (std::exchange(swapped, true)) {
            return;
        }
        stick.engineSql("CREATE TEMP TABLE was AS SELECT id, path FROM Track WHERE id IN (13, 14);"
                        "UPDATE Track SET path = 'moved away' WHERE id = 13;"
                        "UPDATE Track SET path = (SELECT path FROM was WHERE id = 13) WHERE id = 14;"
                        "UPDATE Track SET path = (SELECT path FROM was WHERE id = 14) WHERE id = 13;"
                        "DROP TABLE was;");
    });
    const Run run = runCli(stick, {"copy-beatgrids", "--auto", "--let-player-analyse"});
    check(swapped, "the rows were swapped on the way");
    check(run.exitCode == 0 && run.said.find("left alone, the row names another file now: 2") != std::string::npos
              && run.said.find("names another file now, ") != std::string::npos
              && run.said.find("run this again") != std::string::npos,
          "the two are left alone, with why and what to do");
    // Both still have their grid (gridStartOf() throws where there is none).
    for (const int id : {13, 14}) {
        try {
            testing::gridStartOf(stick.engine, id);
        } catch (const std::exception &e) {
            check(false, "row " + std::to_string(id) + " still has its analysis: " + e.what());
        }
    }
    check(keptFiles() == 3, "the three others are marked, each analysis kept: " + std::to_string(keptFiles()));
}

// #643: the songs in Engine's playlists do not read. The XML would have been
// written without those playlists; none is, and the reason is said.
void exportXmlPlaylistsUnread()
{
    Stick stick;
    stick.bothLibraries();
    const fs::path xml = testing::scratchRoot() / "export-xml-unread.xml";
    std::error_code ec;
    fs::remove(xml, ec);
    testing::UnreadEnginePlaylists damage(stick.mdb);
    const Run unread = runCli(stick, {"export-xml", "--out", pathToUtf8(xml)});
    check(unread.exitCode != 0 && unread.said.find("playlists of this stick's Engine Library could not be read") != std::string::npos
              && unread.said.find("no XML was written") != std::string::npos,
          "it stops and says why");
    check(!fs::exists(xml), "and writes no XML");
    damage.putBack();
    const Run whole = runCli(stick, {"export-xml", "--out", pathToUtf8(xml)});
    check(whole.exitCode == 0 && fs::exists(xml), "with the playlists read it is written");
    fs::remove(xml, ec);
}

// The same for what a rekordbox export changed for Engine: with Engine's
// playlists taken for empty, every song would be told as taken out there.
void syncAfterExportPlaylistsUnread()
{
    Stick stick;
    stick.bothLibraries();
    testing::UnreadEnginePlaylists damage(stick.mdb);
    const Run unread = runCli(stick, {"sync-after-export"});
    check(unread.exitCode == 2 && unread.said.find("playlists of this stick's Engine Library could not be read") != std::string::npos
              && unread.said.find("nothing was compared") != std::string::npos,
          "it stops and says why");
    check(unread.said.find("rekordbox export now:") == std::string::npos, "and proposes nothing");
    damage.putBack();
    const Run whole = runCli(stick, {"sync-after-export"});
    check(whole.exitCode != 2 && whole.said.find("rekordbox export now:") != std::string::npos
              && whole.said.find("could not be read") == std::string::npos,
          "with the playlists read it compares");
}

}  // namespace

int main(int argc, char **argv)
{
    const std::map<std::string, std::function<void()>> cases{
        {"sync_onelibrary_fails", syncOneLibraryFails},
        {"sync_mirror_fails", syncMirrorFails},
        {"sync_onelibrary_row_fails", syncOneLibraryRowFails},
        {"sync_engine_fails", syncEngineFails},
        {"sync_analysis_file_fails", syncAnalysisFileFails},
        {"sync_damaged_tracks", syncDamagedTracks},
        {"sync_damaged_engine_rows", syncDamagedEngineRows},
        {"sync_put_back_fails", syncPutBackFails},
        {"sync_two_sticks", syncTwoSticks},
        {"sync_two_sticks_one_put_back_fails", syncTwoSticksOnePutBackFails},
        {"sync_no_room", syncNoRoom},
        {"sync_after_unfinished_save", syncAfterUnfinishedSave},
        {"sync_forced", syncForced},
        {"sync_forced_put_back", syncForcedPutBack},
        {"consolidate_fails", consolidateFails},
        {"consolidate_not_taken", [] { consolidateNotTaken(false); }},
        {"consolidate_put_back_not_taken", [] { consolidateNotTaken(true); }},
        {"consolidate_no_room", consolidateNoRoom},
        {"consolidate_room_to_the_byte", consolidateRoomToTheByte},
        {"consolidate_one_byte_short", consolidateOneByteShort},
        {"consolidate_engine_fails_after_rekordbox", consolidateEngineFailsAfterRekordbox},
        {"consolidate_engine_refused_after_rekordbox", consolidateEngineRefusedAfterRekordbox},
        {"consolidate_two_sticks", consolidateTwoSticks},
        {"copy_grids_record_fails", copyGridsRecordFails},
        {"copy_grids_row_fails", copyGridsRowFails},
        {"copy_grids_no_room", copyGridsNoRoom},
        {"let_player_analyse_fails", letPlayerAnalyseFails},
        {"let_player_analyse_locked", letPlayerAnalyseLocked},
        {"let_player_analyse_moved_then_waveform", letPlayerAnalyseMovedThenWaveform},
        {"let_player_analyse_rows_swapped", letPlayerAnalyseRowsSwapped},
        {"export_xml_playlists_unread", exportXmlPlaylistsUnread},
        {"sync_after_export_playlists_unread", syncAfterExportPlaylistsUnread},
    };
    const char *ignored = std::getenv("SEABASS_IGNORE_REMOVABLE_MEDIA");
    if (ignored == nullptr || std::string(ignored) != "1") {
        std::cerr << "SEABASS_IGNORE_REMOVABLE_MEDIA is not 1: not run, a real stick could be found\n";
        return 2;
    }
    if (argc != 3 || !cases.contains(argv[2])) {
        std::cerr << "usage: cli_put_back_test <tests/fixtures> <case>\n";
        return 2;
    }
    fixtures = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "home");
    cases.at(argv[2])();
    std::cout << argv[2] << (failures == 0 ? " OK\n" : " FAILED\n");
    return failures == 0 ? 0 : 1;
}
