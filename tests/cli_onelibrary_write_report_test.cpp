// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The CLI's own OneLibraryCueWriter instances (sync, scan's cue
// consolidation) do not go through the GUI's sharedOneLibraryWriter, so
// they report a read-back that could not be made themselves (#161): a
// warning naming the file, the detail in the operation log, and a count
// separate from synced/unwritten. Scan's consolidation reports through the
// writer's own unmade-read-back handler instead (setUnmadeReadBackHandler),
// so cases 3 and 4 test that path. This tests the reporting, with the
// read-back forced to fail with SQLITE_BUSY through the writer's read-back
// hook from case #161 of onelibrary_cue_writer_test -- the result a lock
// held past the read's wait gives -- so the write commits but its
// post-commit check cannot be made.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "cli/console.hpp"
#include "cli/onelibrary_write_report.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::onelibrary;
using namespace seabass::domain;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

std::vector<CuePoint> sampleCues()
{
    CuePoint hot1{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"};
    CuePoint hot2{CuePoint::Kind::Hot, 2, 5500.5, "#00FF00", ""};
    CuePoint mem{CuePoint::Kind::Memory, 0, 12345.0, "#0000FF", "breakdown"};
    return {hot1, hot2, mem};
}

fs::path freshScratch()
{
    fs::path scratch = seabass::testing::scratchRoot() / "seabass_cli_onelibrary_report_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    return scratch;
}

std::string readWholeFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The #161 fixture: a content row naming an analysis file, and a real
// analysis file holding other cues than the ones written, so the write
// changes it.
void createWriteFixture(const fs::path &pioneerRoot, fs::path &extPathOut)
{
    fs::create_directories(pioneerRoot / "rekordbox");
    const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
    {
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
        db.exec("PRAGMA journal_mode=WAL;");
        db.exec(
            "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
            "analysisDataFilePath varchar, rating integer, djComment varchar);");
        db.exec(
            "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
            "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
            "outUsec integer);");
        db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
        db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES (1, 'Test Track', "
                "'/Contents/Test Track.mp3', '/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT');");
    }
    const fs::path extPath = pioneerRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT";
    fs::create_directories(extPath.parent_path());
    fs::copy_file(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox"
                      / "USBANLZ" / "P009" / "00029C89" / "ANLZ0000.EXT",
                  extPath);
    extPathOut = extPath;
}

}  // namespace

int main()
{
    // Case 1 (#161): a write whose post-commit read-back could not be made
    // (the read-back hook forces the verify connection's failure with
    // SQLITE_BUSY, as a lock held past the read's wait gives) must come out
    // of the CLI's reporting as a count of 1 and a warning naming the file,
    // with the detail in the log -- not as a plain success with nothing
    // said.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::path extPath;
        createWriteFixture(pioneerRoot, extPath);
        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const std::string logPath = pathToUtf8(scratch / "operations.log");

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.setReadBackHook([] {
            throw SqlCipherError("onelibrary: database is locked", SQLITE_BUSY);
        });

        std::ostringstream warnings;
        std::streambuf *oldErr = std::cerr.rdbuf(warnings.rdbuf());
        size_t unchecked = 0;
        bool threw = false;
        {
            seabass::infrastructure::logging::FileOperationLog log(logPath);
            const size_t readBacksBefore = writer.unmadeReadBacks().size();
            try {
                writer.writeCuesForPath(filePath, sampleCues());
            } catch (const std::exception &e) {
                threw = true;
                std::cerr.rdbuf(oldErr);
                std::cerr << "FAIL: the write threw instead of recording the unmade read-back: " << e.what()
                          << "\n";
                return 1;
            }
            unchecked = seabass::cli::reportUncheckedReadBacks(
                writer, "Test Track.mp3", readBacksBefore, &log, "test: ");
        }
        std::cerr.rdbuf(oldErr);

        if (threw || writer.unmadeReadBacks().size() != 1) {
            std::cerr << "FAIL: the unmade read-back was not recorded on the writer\n";
            return 1;
        }
        if (unchecked != 1) {
            std::cerr << "FAIL: expected 1 written-but-not-checked, got " << unchecked << "\n";
            return 1;
        }
        const std::string expectedWarning =
            "written to OneLibrary for \"Test Track.mp3\", but it could not be read back to check";
        if (warnings.str().find(expectedWarning) == std::string::npos) {
            std::cerr << "FAIL: the warning did not come out, captured stderr was:\n" << warnings.str() << "\n";
            return 1;
        }
        const std::string logText = readWholeFile(pathFromUtf8(logPath));
        if (logText.find("written to OneLibrary for \"Test Track.mp3\" but the read-back could not be made")
            == std::string::npos) {
            std::cerr << "FAIL: the log line with the file name did not land, log was:\n" << logText << "\n";
            return 1;
        }
        if (logText.find(writer.unmadeReadBacks().front()) == std::string::npos) {
            std::cerr << "FAIL: the log line does not carry the read-back detail, log was:\n" << logText << "\n";
            return 1;
        }
        std::cout << "case 1 (#161 read-back not made (BUSY): the unchecked count, the warning and the log line come "
                     "out, not a plain success) OK\n";
    }

    // Case 2: a write whose read-back WAS made is not reported: count 0 and
    // no warning, so a checked write still looks like the plain success it
    // is.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec(
                "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3');");
        }
        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const std::string logPath = pathToUtf8(scratch / "operations.log");

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        std::ostringstream warnings;
        std::streambuf *oldErr = std::cerr.rdbuf(warnings.rdbuf());
        size_t unchecked = 0;
        {
            seabass::infrastructure::logging::FileOperationLog log(logPath);
            const size_t readBacksBefore = writer.unmadeReadBacks().size();
            writer.writeAnnotationForPath(filePath, 5, "checked");
            unchecked = seabass::cli::reportUncheckedReadBacks(
                writer, "Test Track.mp3", readBacksBefore, &log, "test: ");
        }
        std::cerr.rdbuf(oldErr);

        if (unchecked != 0 || !writer.unmadeReadBacks().empty()) {
            std::cerr << "FAIL: a write whose read-back was made was reported as unchecked (count " << unchecked
                      << ")\n";
            return 1;
        }
        if (warnings.str().find("could not be read back to check") != std::string::npos) {
            std::cerr << "FAIL: a checked write printed the unchecked warning:\n" << warnings.str() << "\n";
            return 1;
        }
        std::cout << "case 2 (a write whose read-back was made is not reported) OK\n";
    }

    // Case 3: the writer handler path (#161): with
    // setUnmadeReadBackHandler() wired to uncheckedReadBackHandler(), a
    // write whose post-commit read-back could not be made (the read-back
    // hook forcing SQLITE_BUSY, as above) is reported from the moment it
    // happens: count 1, the warning naming the file, the detail in the log.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::path extPath;
        createWriteFixture(pioneerRoot, extPath);
        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const std::string logPath = pathToUtf8(scratch / "operations.log");

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.setReadBackHook([] {
            throw SqlCipherError("onelibrary: database is locked", SQLITE_BUSY);
        });

        size_t unchecked = 0;
        bool threw = false;
        std::ostringstream warnings;
        std::streambuf *oldErr = std::cerr.rdbuf(warnings.rdbuf());
        {
            seabass::infrastructure::logging::FileOperationLog log(logPath);
            writer.setUnmadeReadBackHandler([&](const std::string &detail) {
                seabass::cli::uncheckedReadBackHandler("Test Track.mp3", detail, &log, "test: ", unchecked);
            });
            try {
                writer.writeCuesForPath(filePath, sampleCues());
            } catch (const std::exception &) {
                threw = true;
            }
        }
        std::cerr.rdbuf(oldErr);

        if (threw || writer.unmadeReadBacks().size() != 1) {
            std::cerr << "FAIL: the unmade read-back was not recorded on the writer\n";
            return 1;
        }
        if (unchecked != 1) {
            std::cerr << "FAIL: the handler path expected 1 written-but-not-checked, got " << unchecked << "\n";
            return 1;
        }
        const std::string expectedWarning =
            "written to OneLibrary for \"Test Track.mp3\", but it could not be read back to check";
        if (warnings.str().find(expectedWarning) == std::string::npos) {
            std::cerr << "FAIL: the handler's warning did not come out, captured stderr was:\n" << warnings.str()
                      << "\n";
            return 1;
        }
        const std::string logText = readWholeFile(pathFromUtf8(logPath));
        if (logText.find("test: written to OneLibrary for \"Test Track.mp3\" but the read-back could not be made")
            == std::string::npos) {
            std::cerr << "FAIL: the handler's log line with the file name did not land, log was:\n" << logText
                      << "\n";
            return 1;
        }
        if (logText.find(writer.unmadeReadBacks().front()) == std::string::npos) {
            std::cerr << "FAIL: the handler's log line does not carry the read-back detail, log was:\n" << logText
                      << "\n";
            return 1;
        }
        std::cout << "case 3 (#161 read-back not made through setUnmadeReadBackHandler: count 1, the warning naming "
                     "the file, the log line with the detail) OK\n";
    }

    // Case 4: the handler path on a write whose read-back WAS made: count 0
    // and nothing printed.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec(
                "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3');");
        }
        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const std::string logPath = pathToUtf8(scratch / "operations.log");

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        size_t unchecked = 0;
        std::ostringstream warnings;
        std::streambuf *oldErr = std::cerr.rdbuf(warnings.rdbuf());
        {
            seabass::infrastructure::logging::FileOperationLog log(logPath);
            writer.setUnmadeReadBackHandler([&](const std::string &detail) {
                seabass::cli::uncheckedReadBackHandler("Test Track.mp3", detail, &log, "test: ", unchecked);
            });
            writer.writeAnnotationForPath(filePath, 5, "checked");
        }
        std::cerr.rdbuf(oldErr);

        if (unchecked != 0 || !writer.unmadeReadBacks().empty()) {
            std::cerr << "FAIL: the handler path reported a write whose read-back was made (count " << unchecked
                      << ")\n";
            return 1;
        }
        if (!warnings.str().empty()) {
            std::cerr << "FAIL: a checked write printed from the handler, captured stderr was:\n"
                      << warnings.str() << "\n";
            return 1;
        }
        std::cout << "case 4 (the handler path on a checked write: count 0, nothing printed) OK\n";
    }

    // Case 5: the scan wires the handler with an indent, so its warning
    // lines up with the other indented lines of that section ("  also wrote
    // them to the OneLibrary copy"); the log line stays unindented.
    {
        fs::path scratch = freshScratch();
        const std::string logPath = pathToUtf8(scratch / "operations.log");

        size_t unchecked = 0;
        std::ostringstream warnings;
        std::streambuf *oldErr = std::cerr.rdbuf(warnings.rdbuf());
        {
            seabass::infrastructure::logging::FileOperationLog log(logPath);
            seabass::cli::uncheckedReadBackHandler(
                "Test Track.mp3", "onelibrary: the read-back could not be made: database is locked", &log, "rekordbox: ",
                unchecked, "  ");
        }
        std::cerr.rdbuf(oldErr);

        if (unchecked != 1) {
            std::cerr << "FAIL: expected 1 written-but-not-checked, got " << unchecked << "\n";
            return 1;
        }
        const std::string expectedWarning =
            "  written to OneLibrary for \"Test Track.mp3\", but it could not be read back to check";
        if (warnings.str().find(expectedWarning) == std::string::npos) {
            std::cerr << "FAIL: the indented warning did not come out, captured stderr was:\n" << warnings.str() << "\n";
            return 1;
        }
        const std::string logText = readWholeFile(pathFromUtf8(logPath));
        if (logText.find("rekordbox: written to OneLibrary for \"Test Track.mp3\" but the read-back could not be made")
            == std::string::npos) {
            std::cerr << "FAIL: the log line did not land unindented, log was:\n" << logText << "\n";
            return 1;
        }
        std::cout << "case 5 (the scan's handler warning is indented like its section, the log line is not) OK\n";
    }

    std::cout << "All cli_onelibrary_write_report_test cases passed.\n";
    return 0;
}
