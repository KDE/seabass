// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Who has a library file open, as Windows tells it (#520): the names shown,
// what each answer means for "held" and for trusting the file's time, and
// that the open which shares the file with nobody is made at most once per
// question a person waits for, never from a loop.
//
// On Windows a child process (this program, run with --hold) really has the
// file open, and the probe has to list it, leave this process out, and be
// empty once the child is gone.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::infrastructure;
namespace fs = std::filesystem;
using Answer = FileHolders::Answer;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAILED ") << what << "\n";
    failures += ok ? 0 : 1;
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

// The hook answers `answer` for `file`, and leaves every other file to the
// real question.
void answerFor(const fs::path &file, Answer answer, const std::string &name = "Engine DJ")
{
    whoHasOpenForTesting() = [file, answer, name](const std::string &path) -> std::optional<FileHolders> {
        if (pathFromUtf8(path) != file) {
            return std::nullopt;
        }
        FileHolders holders{answer, {}};
        if (answer == Answer::Others) {
            holders.others.emplace_back(4242, name);
        }
        return holders;
    };
}

#if defined(_WIN32)
// The child: has `file` open as SQLite does (shared for reading and
// writing), says so with a file beside it, and lets go once told to.
int holdUntilTold(const std::string &file)
{
    HANDLE h = CreateFileW(pathFromUtf8(file).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return 2;
    }
    write(pathFromUtf8(file + ".holding"), "yes");
    std::error_code ec;
    for (int i = 0; i < 3000 && !fs::exists(pathFromUtf8(file + ".letgo"), ec); ++i) {
        Sleep(20);
    }
    CloseHandle(h);
    return 0;
}

void childHolds(const fs::path &file)
{
    wchar_t self[32768];
    const DWORD length = GetModuleFileNameW(nullptr, self, 32768);
    check(length > 0 && length < 32768, "the test knows where it runs from");
    std::wstring command = L"\"" + std::wstring(self, length) + L"\" --hold \"" + file.wstring() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION child{};
    const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &child);
    check(started, "the child starts");
    if (!started) {
        return;
    }
    const fs::path holding = pathFromUtf8(pathToUtf8(file) + ".holding");
    std::error_code ec;
    for (int i = 0; i < 500 && !fs::exists(holding, ec); ++i) {
        Sleep(20);
    }
    check(fs::exists(holding, ec), "the child has the file open");

    const std::uint64_t opens = opensWithoutSharing();
    FileHolders holders = whoHasOpen(pathToUtf8(file));
    bool listsChild = false;
    bool listsUs = false;
    std::string name;
    for (const auto &[pid, shown] : holders.others) {
        listsChild = listsChild || pid == child.dwProcessId;
        listsUs = listsUs || pid == GetCurrentProcessId();
        name = pid == child.dwProcessId ? shown : name;
    }
    check(holders.answer == Answer::Others && listsChild && !listsUs, "Windows lists the child, and not this process");
    check(name == "file_holders_test", "by the name of its program: " + name);
    check(opensWithoutSharing() == opens, "asking opened nothing shared with nobody");
    // The question shares the file with everybody: the child could open it
    // again meanwhile, and so can we.
    HANDLE ours = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    check(ours != INVALID_HANDLE_VALUE, "this process opens it beside the child");
    check(whoHasOpen(pathToUtf8(file)).answer == Answer::Others, "with ours open too, still another program's");

    write(pathFromUtf8(pathToUtf8(file) + ".letgo"), "now");
    check(WaitForSingleObject(child.hProcess, 30000) == WAIT_OBJECT_0, "the child lets go and ends");
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    holders = whoHasOpen(pathToUtf8(file));
    // Where the question's own open is in Windows' answer, ours can't be told
    // from it, and only ours is Nobody.
    check((holders.answer == Answer::OnlyUs || holders.answer == Answer::Nobody) && holders.others.empty(),
          "only ours is left: OnlyUs, or Nobody where the question sees itself: " + std::to_string(static_cast<int>(holders.answer)));
    check(fileIsHeldOpen(pathToUtf8(file)) == (holders.answer == Answer::OnlyUs), "OnlyUs counts as held for a replace");
    check(mayTrustTimeOf(pathToUtf8(file)), "and either way its time counts");
    CloseHandle(ours);
    check(whoHasOpen(pathToUtf8(file)).answer == Answer::Nobody, "and once ours is closed: nobody");
}
#endif

}  // namespace

int main(int argc, char **argv)
{
#if defined(_WIN32)
    if (argc == 3 && std::string(argv[1]) == "--hold") {
        return holdUntilTold(argv[2]);
    }
#else
    (void)argc;
    (void)argv;
#endif
    const fs::path root = testing::scratchRoot() / "seabass_file_holders_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const fs::path song = root / "Contents" / "song.mp3";
    write(db, "m.db");
    write(song, "song");

    // The names shown.
    check(programNameOfImage("C:\\Program Files\\rekordbox\\rekordbox 7.2.18\\rekordbox.exe") == "rekordbox", "rekordbox.exe: rekordbox");
    check(programNameOfImage("C:\\Program Files\\Pioneer\\rekordbox 6\\Rekordbox.EXE") == "rekordbox", "in any case: rekordbox");
    check(programNameOfImage("C:\\Program Files\\Pioneer\\rekordbox 7\\rekordboxAgent.exe") == "rekordbox", "rekordbox's agent: rekordbox");
    check(programNameOfImage("C:\\Program Files\\Engine DJ\\Engine DJ.exe") == "Engine DJ", "Engine DJ.exe: Engine DJ");
    check(programNameOfImage("C:\\Program Files\\Mixxx\\mixxx.exe") == "Mixxx", "mixxx.exe: Mixxx");
    check(programNameOfImage("D:/Tools/Scanner Pro.exe") == "Scanner Pro", "any other: its name without .exe");
    check(programNameOfImage("").empty(), "none given: no name");

    check(holderName({Answer::Others, {{4242, "Engine DJ"}}}) == "Engine DJ", "one program, named: its name");
    check(holderName({Answer::Others, {{1, "Engine DJ"}, {2, "Engine DJ"}}}) == "Engine DJ", "the same program twice: its name");
    check(holderName({Answer::Others, {{4242, ""}}}) == "another program", "a program Windows did not name: another program");
    check(holderName({Answer::Others, {{1, "Engine DJ"}, {2, ""}}}) == "another program", "one of two unnamed: another program");
    check(holderName({Answer::Others, {{1, "Engine DJ"}, {2, "rekordbox"}}}) == "another program", "two programs: another program");
    check(holderName({Answer::CannotTell, {}}) == "another program", "can't tell: another program");

    // Which files are asked about.
    check(asksWhoHasOpen(pathToUtf8(db)) && asksWhoHasOpen(pathToUtf8(db) + "-wal") && asksWhoHasOpen(pathToUtf8(db) + "-journal")
              && asksWhoHasOpen("/stick/PIONEER/rekordbox/export.pdb") && asksWhoHasOpen("/stick/PIONEER/rekordbox/exportLibrary.db"),
          "a library's files and its logs are asked about");
    check(asksWhoHasOpen("/stick/PIONEER/rekordbox/EXPORT.PDB") && asksWhoHasOpen("/stick/Engine Library/Database2/M.DB-WAL"),
          "in any case");
    check(!asksWhoHasOpen(pathToUtf8(song)) && !asksWhoHasOpen("/stick/PIONEER/USBANLZ/P000/0000/ANLZ0000.DAT"),
          "songs and analysis files are not");

    // What each answer means, for a library file.
    const std::string file = pathToUtf8(db);
    const std::uint64_t opensBefore = opensWithoutSharing();
    answerFor(db, Answer::Others);
    check(fileIsHeldOpen(file) && !mayTrustTimeOf(file), "another program: held, and its time does not count");
    answerFor(db, Answer::OnlyUs);
    check(fileIsHeldOpen(file) && mayTrustTimeOf(file), "only Seabass: held for a replace, and its time counts");
    answerFor(db, Answer::Nobody);
    check(!fileIsHeldOpen(file) && mayTrustTimeOf(file), "nobody: not held, and its time counts");
    answerFor(db, Answer::CannotTell);
    check(fileIsHeldOpen(file) && !mayTrustTimeOf(file), "can't tell, outside a question: held, and its time does not count");
    check(opensWithoutSharing() == opensBefore, "and none of that opened it shared with nobody");
    // A folder, or a file that is not there, nobody can have open.
    answerFor(root / "Engine Library" / "Database2", Answer::CannotTell);
    check(!fileIsHeldOpen(pathToUtf8(root / "Engine Library" / "Database2")), "can't tell for a folder: not held");
    answerFor(root / "gone.db", Answer::CannotTell);
    check(!fileIsHeldOpen(pathToUtf8(root / "gone.db")), "can't tell for a file that is not there: not held");

    // Songs are not asked about at all.
    answerFor(song, Answer::Others);
    check(!fileIsHeldOpen(pathToUtf8(song)) && mayTrustTimeOf(pathToUtf8(song)), "a song is not asked about");

    // The test hook that makes a replace fail still says held, first.
    answerFor(db, Answer::Nobody);
    fileIsOpenForTesting() = [&](const std::string &path) { return path == file; };
    check(fileIsHeldOpen(file), "fileIsOpenForTesting() still holds a file");
    fileIsOpenForTesting() = nullptr;

    // A question a person waits for: the open shared with nobody once, and
    // that answer for the rest of the question.
    answerFor(db, Answer::CannotTell);
    {
        const HeldOpenQuestion question;
        const std::uint64_t before = opensWithoutSharing();
        const bool held = fileIsHeldOpenForAPerson(file);
        check(opensWithoutSharing() == before + 1, "a person's question opens it once");
#if !defined(_WIN32)
        check(!held, "and off Windows that open finds nobody");
#endif
        bool same = fileIsHeldOpenForAPerson(file) == held;
        for (int i = 0; i < 5; ++i) {
            same = same && fileIsHeldOpen(file) == held;
        }
        check(same, "the rest of the question goes by that answer");
        check(opensWithoutSharing() == before + 1, "without opening it again");
        // That open says who has it in that instant, not that a program
        // opening it later would move its time: that still can't be told.
        check(!mayTrustTimeOf(file), "and its time still does not count");
        {
            const HeldOpenQuestion inner;
            check(fileIsHeldOpen(file) == held && opensWithoutSharing() == before + 1, "a question within it keeps the answer");
        }
        // A person waits on: a file that look found free is not opened
        // again. Such an open in the instant a program starts can make it
        // open the library read-only; at a file somebody has it is refused
        // and holds nothing.
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        (void)fileIsHeldOpenForAPerson(file);
        (void)fileIsHeldOpenForAPerson(file);
        check(held || opensWithoutSharing() == before + 1,
              "a free file is looked at once in the question, also two seconds on: opened " + std::to_string(opensWithoutSharing() - before)
                  + " times");
        for (int i = 0; i < 5; ++i) {
            (void)fileIsHeldOpen(file);
            (void)mayTrustTimeOf(file);
        }
        check(held || opensWithoutSharing() == before + 1, "nor ever from what loops ask");
    }
    // A file that look found held is looked at again after a while, so a save
    // goes on once the program lets go; then free stays.
    {
        bool holding = true;
        openWithoutSharingForTesting() = [&](const std::string &path) -> std::optional<bool> {
            return path == file ? std::optional<bool>(holding) : std::nullopt;
        };
        const HeldOpenQuestion question;
        const std::uint64_t before = opensWithoutSharing();
        check(fileIsHeldOpenForAPerson(file) && opensWithoutSharing() == before + 1, "held at the look: held, opened once");
        check(fileIsHeldOpenForAPerson(file) && fileIsHeldOpen(file) && opensWithoutSharing() == before + 1,
              "and right after: still held, not opened again");
        holding = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        check(!fileIsHeldOpenForAPerson(file) && opensWithoutSharing() == before + 2,
              "two seconds on: looked at again, and free once the program let go: opened " + std::to_string(opensWithoutSharing() - before)
                  + " times");
        holding = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        const bool heldLater = fileIsHeldOpenForAPerson(file);
        check(!heldLater && opensWithoutSharing() == before + 2,
              "found free, it stays free for the rest of the question: opened " + std::to_string(opensWithoutSharing() - before) + " times");
        check(!mayTrustTimeOf(file), "and its time still does not count");
        openWithoutSharingForTesting() = nullptr;
    }
    {
        const std::uint64_t before = opensWithoutSharing();
        check(fileIsHeldOpen(file) && fileIsHeldOpenForAPerson(file) && opensWithoutSharing() == before,
              "after the question, and outside any: held again, with nothing opened");
    }

    // The real question: off Windows nobody, on Windows nothing for a folder
    // or a file that is not there.
    whoHasOpenForTesting() = nullptr;
#if defined(_WIN32)
    check(whoHasOpen(pathToUtf8(root / "Engine Library")).answer == Answer::CannotTell, "a folder: can't tell");
    check(whoHasOpen(pathToUtf8(root / "gone.db")).answer == Answer::CannotTell, "a file that is not there: can't tell");
    check(whoHasOpen(file).answer == Answer::Nobody, "a file nobody has open: nobody");
    childHolds(db);
#else
    check(whoHasOpen(file).answer == Answer::Nobody && whoHasOpen(pathToUtf8(root / "gone.db")).answer == Answer::Nobody,
          "off Windows: nobody");
#endif

    fs::remove_all(root, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
