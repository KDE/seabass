// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The operation log is the on-stick record of what Seabass wrote to
// somebody's library: the thing that is read, without Seabass running,
// when working out what a save did. Two ways it can fail are silent by
// design, and both were untested.
//
//   - The log lives under <stick>/Seabass, and an ofstream will not
//     create a directory. A log that never opened drops every line and
//     says nothing.
//   - record() deliberately swallows a failed open, because a stick that
//     cannot be written must not fail the save that was trying to
//     describe itself. So nothing in the calling code can notice.
//
// Between them, the only place either can be caught is here.

#include <cassert>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "seabass_version.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::logging::FileOperationLog;
using seabass::infrastructure::logging::writerLine;

namespace
{

std::vector<std::string> linesOf(const fs::path &file)
{
    std::vector<std::string> lines;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

// "2026-09-22T17:45:03  message": an ISO timestamp to the second, two
// spaces, then the message exactly as it was handed over. Checked
// structurally rather than against a clock, which would be a race.
bool looksLikeARecordOf(const std::string &line, const std::string &message)
{
    if (line.size() < 21) {
        return false;
    }
    for (size_t i = 0; i < 19; ++i) {
        const char c = line[i];
        const bool expectedDigit = (i != 4 && i != 7 && i != 10 && i != 13 && i != 16);
        if (expectedDigit && std::isdigit(static_cast<unsigned char>(c)) == 0) {
            return false;
        }
    }
    if (line[4] != '-' || line[7] != '-' || line[10] != 'T' || line[13] != ':' || line[16] != ':') {
        return false;
    }
    return line.substr(19) == "  " + message;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "file_operation_log_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    // The regression this was fixed for: the log's directory does not
    // exist yet, which is every first save to a stick that has never
    // seen Seabass. Before create_directories() was added here, every
    // line of that save's record went nowhere.
    {
        const fs::path logFile = root / "stick" / "Seabass" / "operations.log";
        fs::create_directories(root / "stick" / "PIONEER", ec);  // a stick: it holds a library
        assert(!fs::exists(logFile.parent_path()));
        FileOperationLog log(seabass::pathToUtf8(logFile), seabass::pathToUtf8(root / "stick"));
        log.record("wrote export.pdb");

        assert(fs::exists(logFile));
        const auto lines = linesOf(logFile);
        assert(lines.size() == 2);
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "wrote export.pdb"));
    }

    // A stick that was pulled has no root any more: the log makes nothing at its place (the folder would be
    // on the computer's own disk, where the next mount of the stick is meant to be), and the record is
    // dropped without failing anything (#308).
    {
        const fs::path logFile = root / "pulled-stick" / "Seabass" / "seabass.log";
        FileOperationLog log(seabass::pathToUtf8(logFile), seabass::pathToUtf8(root / "pulled-stick"));
        log.record("wrote export.pdb");
        if (fs::exists(root / "pulled-stick")) {
            std::cerr << "the log made the root of a stick that is not there\n";
        }
        assert(!fs::exists(root / "pulled-stick") && "no folder is made where the stick was");
    }

    // Which Seabass wrote: its version, channel and system, before the
    // first line of every log object, so of every save.
    {
        const std::string line = writerLine();
        assert(line.starts_with(std::string("Seabass ") + seabass::version::Number + " (" + seabass::version::Channel));
        // No commit given: none named.
        assert(line.starts_with(std::string("Seabass ") + seabass::version::Number + " (" + seabass::version::Channel + ") on "));
        // main() gives it: named after the channel.
        seabass::infrastructure::logging::setWriterCommit("v1.2.3-4-gabcdef12");
        const std::string named = writerLine();
        assert(named.starts_with(std::string("Seabass ") + seabass::version::Number + " ("
                                 + seabass::version::Channel + ", v1.2.3-4-gabcdef12) on "));
        seabass::infrastructure::logging::setWriterCommit("");
        assert(line.size() > line.find(") on ") + 5);
        assert(line.find('\n') == std::string::npos);
    }

    // A log nothing is recorded in writes nothing, the writer's line
    // included: opening one must not create a file on a stick.
    {
        const fs::path logFile = root / "silent" / "operations.log";
        {
            FileOperationLog log(seabass::pathToUtf8(logFile));
        }
        assert(!fs::exists(logFile));
    }

    // Lines from one log object, in the order they were recorded. The
    // stream is opened once and kept, which is the whole point of the
    // object, so the second line must not be the first one overwritten.
    {
        const fs::path logFile = root / "ordered" / "operations.log";
        FileOperationLog log(seabass::pathToUtf8(logFile));
        log.record("first");
        log.record("second");
        log.record("third");

        const auto lines = linesOf(logFile);
        assert(lines.size() == 4);
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "first"));
        assert(looksLikeARecordOf(lines[2], "second"));
        assert(looksLikeARecordOf(lines[3], "third"));
    }

    // A later run appends to what the earlier one left. This is a
    // forensic record of the stick's whole history, not of one session:
    // opening it std::ios::trunc would erase the save before last, and
    // nothing in the app would report that it had.
    {
        const fs::path logFile = root / "appending" / "operations.log";
        {
            FileOperationLog first(seabass::pathToUtf8(logFile));
            first.record("run one");
        }
        {
            FileOperationLog second(seabass::pathToUtf8(logFile));
            second.record("run two");
        }

        const auto lines = linesOf(logFile);
        assert(lines.size() == 4);
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "run one"));
        assert(looksLikeARecordOf(lines[2], writerLine()));
        assert(looksLikeARecordOf(lines[3], "run two"));
    }

    // Two logs open on the same file at once, which is two Seabass
    // processes with one stick between them. Both handles are in append
    // mode and every line is one write, so lines interleave but none is
    // torn: each of the six comes back whole and attributable.
    {
        const fs::path logFile = root / "interleaved" / "operations.log";
        FileOperationLog a(seabass::pathToUtf8(logFile));
        FileOperationLog b(seabass::pathToUtf8(logFile));
        for (int i = 0; i < 3; ++i) {
            a.record("from A " + std::to_string(i));
            b.record("from B " + std::to_string(i));
        }

        const auto lines = linesOf(logFile);
        assert(lines.size() == 8);
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "from A 0"));
        assert(looksLikeARecordOf(lines[2], writerLine()));
        assert(looksLikeARecordOf(lines[3], "from B 0"));
        for (int i = 1; i < 3; ++i) {
            assert(looksLikeARecordOf(lines[2 + i * 2], "from A " + std::to_string(i)));
            assert(looksLikeARecordOf(lines[3 + i * 2], "from B " + std::to_string(i)));
        }
    }

    // The log cannot be opened at all, because its parent is a file
    // rather than a directory. record() must return quietly: a stick
    // that cannot be written must not take the save down with it.
    //
    // Worth saying what this case can and cannot see. It pins the
    // observable contract -- three records, no throw, and nothing
    // scribbled on the file in the way. It does NOT pin the `if
    // (!m_out) return;` guard: deleting that guard leaves this green,
    // because writing to a stream that never opened only sets failbit.
    // The guard is there for the day someone enables exceptions on the
    // stream, and no test in this file would notice its removal today.
    {
        const fs::path blocker = root / "not-a-directory";
        std::ofstream(blocker) << "I am a file\n";
        const fs::path logFile = blocker / "Seabass" / "operations.log";

        FileOperationLog log(seabass::pathToUtf8(logFile));
        log.record("first attempt");
        log.record("second attempt");
        log.record("third attempt");

        assert(fs::is_regular_file(blocker));
        assert(linesOf(blocker).size() == 1);  // and it did not scribble on it
    }

#if defined(__linux__)
    // A stick that was full, and has room again (#471): the line that did
    // not go in is written then, and so is what happens from then on. A log
    // whose write failed used to drop every line after it, so Free Up
    // Space's own deletions were in no log.
    {
        const fs::path logFile = root / "full" / "operations.log";
        fs::create_directories(logFile.parent_path());
        fs::create_symlink("/dev/full", logFile);
        FileOperationLog log(seabass::pathToUtf8(logFile));
        log.record("no room for this");
        fs::remove(logFile);
        log.record("deleted a file");
        log.record("deleted another");

        const auto lines = linesOf(logFile);
        assert(lines.size() == 4 && "every line, once there is room again");
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "no room for this"));
        assert(looksLikeARecordOf(lines[2], "deleted a file"));
        assert(looksLikeARecordOf(lines[3], "deleted another"));
    }

    // It had room for a part of the line: that part keeps its own line.
    {
        const fs::path logFile = root / "cut" / "operations.log";
        fs::create_directories(logFile.parent_path());
        fs::create_symlink("/dev/full", logFile);
        FileOperationLog log(seabass::pathToUtf8(logFile));
        log.record("no room for this");
        fs::remove(logFile);
        std::ofstream(logFile, std::ios::binary) << "2026-09-22T17:45:03  Seab";
        log.record("deleted a file");

        const auto lines = linesOf(logFile);
        assert(lines.size() == 4 && "the line cut short, then every line whole");
        assert(lines[0] == "2026-09-22T17:45:03  Seab");
        assert(looksLikeARecordOf(lines[1], writerLine()));
        assert(looksLikeARecordOf(lines[2], "no room for this"));
        assert(looksLikeARecordOf(lines[3], "deleted a file"));
    }
#endif

    // A message carrying a newline is written as given, so it reads back
    // as two records. Nothing in Seabass passes one today; pinned here
    // so that if something starts to, this says what the log will do
    // with it rather than the log quietly becoming unreadable.
    {
        const fs::path logFile = root / "newline" / "operations.log";
        FileOperationLog log(seabass::pathToUtf8(logFile));
        log.record("two\nlines");

        const auto lines = linesOf(logFile);
        assert(lines.size() == 3);
        assert(looksLikeARecordOf(lines[0], writerLine()));
        assert(looksLikeARecordOf(lines[1], "two"));
        assert(lines[2] == "lines");  // no timestamp: it is not a record of its own
    }

    fs::remove_all(root, ec);
    std::cout << "file_operation_log_test passed\n";
    return 0;
}
