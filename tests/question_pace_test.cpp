// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The pace of the question who has a file open, asked from a loop that waits
// for another program to let go (#541). On Windows each question takes the
// system some 20 ms: a loop asks at once, then, while the file is held, every
// 200 ms; a file found free is asked about again every time, so nothing is
// done on an old "free". Counted through the test hooks, on a clock of the
// test's own, which runs a wait of seconds at once.

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/question_pace.hpp"
#include "infrastructure/time_tells.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::infrastructure;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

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

// The test's clock: it moves only when a loop sleeps, or the test moves it.
struct FakeClock
{
    PaceClock::time_point now{};
    int sleeps = 0;

    FakeClock()
    {
        paceClockForTesting().now = [this] { return now; };
        paceClockForTesting().sleepFor = [this](std::chrono::milliseconds pause) {
            now += pause;
            ++sleeps;
        };
    }
    ~FakeClock() { paceClockForTesting() = {}; }
    FakeClock(const FakeClock &) = delete;
    FakeClock &operator=(const FakeClock &) = delete;
};

// whoHasOpen() for `file`: held by Engine DJ while `held` says so, every
// question counted. Any other file goes to the real question.
struct Holder
{
    std::string file;
    std::function<bool()> held;
    int asked = 0;

    Holder(const fs::path &path, std::function<bool()> heldNow)
        : file(pathToUtf8(path))
        , held(std::move(heldNow))
    {
        whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<FileHolders> {
            if (path != file) {
                return std::nullopt;
            }
            ++asked;
            return held() ? FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}}
                          : FileHolders{FileHolders::Answer::Nobody, {}};
        };
    }
    ~Holder() { whoHasOpenForTesting() = nullptr; }
    Holder(const Holder &) = delete;
    Holder &operator=(const Holder &) = delete;
};

// Loop 2: a log beside a database another program holds for longer than the
// wait. Its content is looked at every 25 ms as before, the question asked at
// once and then every 200 ms: 10 or 11 times in 2 s, not 81.
void heldLogForTheWholeWait(const fs::path &root)
{
    const fs::path wal = root / "held" / "m.db-wal";
    write(wal, "a log with content");
    FakeClock clock;
    Holder holder(wal, [] { return true; });
    const bool content = sidecarStillHoldsContent(wal);
    check(content, "loop 2, held for the whole wait: taken for a log with content");
    check(holder.asked >= 10 && holder.asked <= 12,
          "loop 2, held for 2 s: asked " + std::to_string(holder.asked) + " times, once at once and then every 200 ms");
    check(clock.sleeps == 80, "loop 2, held for 2 s: its content still looked at every 25 ms (" + std::to_string(clock.sleeps)
                                  + " waits of 25 ms)");
    check(holder.asked <= clock.sleeps + 1, "loop 2: never two questions in one pass");
}

// Loop 2: held at once, let go of 60 ms later, within the 200 ms the held
// answer is kept for. The wait goes on to the next question, and what it says
// then is gone by an answer of that pass.
void logLetGoWithinThePace(const fs::path &root)
{
    const fs::path wal = root / "let-go" / "m.db-wal";
    write(wal, "a log with content");
    FakeClock clock;
    const PaceClock::time_point began = clock.now;
    Holder holder(wal, [&] { return clock.now - began < 60ms; });
    const bool content = sidecarStillHoldsContent(wal);
    check(content, "loop 2, let go of within the pace: what it holds says it");
    check(holder.asked == 2, "loop 2, let go of within the pace: asked twice, at once and once after 200 ms ("
                                 + std::to_string(holder.asked) + ")");
    check(clock.now - began == 200ms, "loop 2, let go of within the pace: it waited on for 200 ms, not past the next question");
}

// The pace itself, for any question: held answers kept for 200 ms, free ones
// never; askAfresh() asks.
void thePace()
{
    FakeClock clock;
    QuestionPace pace;
    int asked = 0;
    bool held = true;
    const auto ask = [&] {
        ++asked;
        return held;
    };
    for (int i = 0; i <= 80; ++i) {
        pace.held("m.db", ask);
        clock.now += 25ms;
    }
    check(asked == 11, "the pace, held for 2 s, looked at every 25 ms: asked " + std::to_string(asked) + " times");

    asked = 0;
    held = false;
    pace.askAfresh("m.db");
    for (int i = 0; i < 5; ++i) {
        check(!pace.held("m.db", ask), "the pace: free is free");
    }
    check(asked == 5, "the pace: a file found free is asked about every time (" + std::to_string(asked) + " of 5)");

    asked = 0;
    held = true;
    QuestionPace two;
    two.held("a.db", ask);
    two.held("b.db", ask);
    check(asked == 2, "the pace is per file: another file is asked about at once");
    QuestionPace another;
    another.held("a.db", ask);
    check(asked == 3, "the pace is per wait: a new one asks at once");
}

// #520's question, for a file that is not a library's: the open shared with
// nobody, paced the same. The program has the song, and lets go of it 50 ms
// later. The old "held" is kept until a question is due, never acted on as
// free; and a fresh "free" is not kept either, when the program takes the
// file again.
void openSharedWithNobodyPaced(const fs::path &root)
{
    const fs::path song = root / "Contents" / "song.mp3";
    write(song, "song");
    const std::string path = pathToUtf8(song);
    FakeClock clock;
    const PaceClock::time_point began = clock.now;
    bool takenAgain = false;
    int opens = 0;
    openWithoutSharingForTesting() = [&](const std::string &file) -> std::optional<bool> {
        if (file != path) {
            return std::nullopt;
        }
        ++opens;
        return takenAgain || clock.now - began < 50ms;
    };
    QuestionPace pace;
    check(pace.held(path) && opens == 1, "#520's question, paced: held, by one open shared with nobody");
    clock.now += 100ms;  // let go of at 50 ms
    check(pace.held(path) && pace.lastFromMemory() && opens == 1,
          "#520's question, paced: within 200 ms still held, without another open");
    pace.askAfresh(path);
    check(!pace.held(path) && !pace.lastFromMemory() && opens == 2,
          "#520's question, paced: asked afresh before a step, it is free by an open of that moment");
    takenAgain = true;
    clock.now += 10ms;
    check(pace.held(path) && opens == 3, "#520's question, paced: free is not kept, taken again it is held at the next look");
    openWithoutSharingForTesting() = nullptr;
}

// Loop 4: one question a pass. The answer that finds the library held names
// its holder too.
void timeTellsAsksOnce(const fs::path &root)
{
    const fs::path db = root / "time" / "m.db";
    write(db, "a library");
    fs::last_write_time(db, fs::file_time_type::clock::now() - 1h);
    Holder holder(db, [] { return true; });
    TimeTells time({pathToUtf8(db)});
    const bool tells = time.lookAgain();
    check(!tells && time.held() == pathToUtf8(db), "loop 4: a library another program has ends the wait");
    check(time.heldBy() == "Engine DJ", "loop 4: by name, from that same answer");
    check(holder.asked == 1, "loop 4: one question in the pass, not one for whether and one for whom ("
                                 + std::to_string(holder.asked) + ")");
}

#if !defined(_WIN32)
// Off Windows nobody is ever found holding a file (whoHasOpen() answers
// Nobody), so nothing is taken from an earlier answer: every pass asks, and
// does what it did before.
void outsideWindowsUnchanged(const fs::path &root)
{
    const fs::path wal = root / "linux" / "m.db-wal";
    write(wal, "a log with content");
    const std::string path = pathToUtf8(wal);
    int asked = 0;
    whoHasOpenForTesting() = [&](const std::string &file) -> std::optional<FileHolders> {
        asked += file == path ? 1 : 0;
        return std::nullopt;  // the system's own answer
    };
    FakeClock clock;
    check(sidecarStillHoldsContent(wal) && asked == 1 && clock.sleeps == 0,
          "outside Windows, loop 2: nobody holds the log, asked once and not waited for, as before");
    QuestionPace pace;
    asked = 0;
    for (int i = 0; i < 5; ++i) {
        check(!pace.held(path), "outside Windows: nobody holds it");
    }
    check(asked == 5, "outside Windows: asked every time, nothing kept (" + std::to_string(asked) + " of 5)");
    whoHasOpenForTesting() = nullptr;
}
#endif

}  // namespace

int main()
{
    const fs::path root = testing::scratchRoot() / "seabass_question_pace_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    heldLogForTheWholeWait(root);
    logLetGoWithinThePace(root);
    thePace();
    openSharedWithNobodyPaced(root);
    timeTellsAsksOnce(root);
#if !defined(_WIN32)
    outsideWindowsUnchanged(root);
#endif
    fs::remove_all(root, ec);
    if (failures != 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all checks passed\n";
    return 0;
}
