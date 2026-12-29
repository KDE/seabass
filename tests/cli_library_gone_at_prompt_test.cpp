// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308: `seabass sync` asks "Apply the N change(s) above?" after it has read the libraries. A stick pulled
// while that question waits, on a mount point that stays (fstab, a manual mount), leaves an empty folder where
// the library was; answering y must not make the locks, the backup and the log on the computer's own disk.
// The CLI refuses the run (requireLibraryFolderThere): this drives the real binary through a pseudo-terminal
// (the question is only asked on a terminal), takes the engine library away at the question, leaves an empty
// folder at its place, answers y, and checks the refusal says what, why and what to do next and that nothing
// was made.
//
// POSIX only: Windows has no pseudo-terminal to drive the question with.
//
// usage: cli_library_gone_at_prompt_test <seabass-cli> <fixture library folder with rekordbox/ and engine/>

#include <cassert>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;

namespace
{

// Reads what the CLI prints until `until` appears (or, with an empty one, until it ends); false after `seconds`
// with nothing more, or at the end of its output.
bool readUntil(int fd, std::string &seen, const std::string &until, int seconds)
{
    for (;;) {
        if (!until.empty() && seen.find(until) != std::string::npos) {
            return true;
        }
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, seconds * 1000) <= 0) {
            return false;
        }
        char buffer[4096];
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n <= 0) {
            return until.empty();
        }
        seen.append(buffer, static_cast<size_t>(n));
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: cli_library_gone_at_prompt_test <seabass-cli> <fixture library folder>\n";
        return 2;
    }
    const fs::path cli = argv[1];
    const fs::path fixture = argv[2];
    const fs::path root = seabass::testing::scratchRoot() / "seabass_cli_library_gone_at_prompt_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    fs::copy(fixture, root / "stick", fs::copy_options::recursive, ec);
    assert(!ec && "the fixture is copied");
    const fs::path stick = root / "stick";
    const fs::path engine = stick / "engine";
    const fs::path away = root / "engine-pulled";

    const std::string rekordboxArg = seabass::pathToUtf8(stick / "rekordbox");
    const std::string engineArg = seabass::pathToUtf8(engine);
    int master = -1;
    const pid_t child = ::forkpty(&master, nullptr, nullptr, nullptr);
    if (child == 0) {
        ::setenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1", 1);
        ::execl(cli.c_str(), cli.c_str(), "sync", "--rekordbox", rekordboxArg.c_str(), "--engine", engineArg.c_str(),
                static_cast<char *>(nullptr));
        ::_exit(127);
    }
    if (child < 0) {
        std::cerr << "FAIL: no pseudo-terminal could be made\n";
        return 1;
    }

    std::string out;
    const bool asked = readUntil(master, out, "[y/N]", 120);
    if (!asked) {
        std::cerr << "FAIL: the question was not asked; the output was:\n" << out << "\n";
        ::kill(child, SIGKILL);
        ::waitpid(child, nullptr, 0);
        return 1;
    }

    // The stick is pulled and its mount point stays: an empty folder where the library was.
    fs::rename(engine, away, ec);
    assert(!ec);
    fs::create_directory(engine, ec);
    assert(!ec);
    const char answer[] = "y\n";
    const ssize_t written = ::write(master, answer, sizeof answer - 1);
    assert(written == static_cast<ssize_t>(sizeof answer - 1));
    (void)written;
    const bool ended = readUntil(master, out, "", 120);
    int status = 0;
    if (!ended) {
        // A CLI that does not come back must fail the test, not hold it until ctest's timeout.
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
        ::close(master);
        std::cerr << "FAIL: the CLI did not end in 120 seconds after the answer; the output was:\n" << out << "\n";
        return 1;
    }
    ::waitpid(child, &status, 0);
    ::close(master);

    int problems = 0;
    const auto fail = [&](const std::string &what) {
        ++problems;
        std::cerr << "FAIL: " << what << "\n";
    };
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 0) {
        fail("the run did not end with an error");
    }
    // What happened, why, and what to do next.
    for (const char *part : {"is no longer there", "was the stick pulled", "nothing more was changed", "Put it back"}) {
        if (out.find(part) == std::string::npos) {
            fail(std::string("the message does not say \"") + part + "\"");
        }
    }
    if (!fs::is_empty(engine)) {
        fail("something was made in the empty folder at the library's place");
    }
    if (fs::exists(stick / "Seabass")) {
        fail("a Seabass folder (locks, backups, log) was made at the stick's root");
    }
    if (problems != 0) {
        std::cerr << "output was:\n" << out << "\n";
        return 1;
    }
    std::cout << "cli_library_gone_at_prompt_test: the run is refused, with its reason, and nothing is made\n";
    return 0;
}
