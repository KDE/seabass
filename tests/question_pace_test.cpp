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
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "infrastructure/content_stamp.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/question_pace.hpp"
#include "infrastructure/settle_for_put_back.hpp"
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


// whoHasOpen() for the files of one library, each answered and counted on its
// own: `heldUntil` says till when another program has it (no value: nobody
// ever has).
struct Library
{
    struct File
    {
        std::string path;
        std::optional<PaceClock::time_point> heldUntil;
        int asked = 0;
        PaceClock::time_point lastAsked{};
    };
    std::vector<File> files;

    explicit Library(std::vector<File> answered)
        : files(std::move(answered))
    {
        whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<FileHolders> {
            for (File &file : files) {
                if (file.path == path) {
                    ++file.asked;
                    file.lastAsked = paceNow();
                    return file.heldUntil && paceNow() < *file.heldUntil
                               ? FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}}
                               : FileHolders{FileHolders::Answer::Nobody, {}};
                }
            }
            return std::nullopt;
        };
    }
    ~Library() { whoHasOpenForTesting() = nullptr; }
    Library(const Library &) = delete;
    Library &operator=(const Library &) = delete;
    File &operator[](std::size_t i) { return files[i]; }
};

// Loop 3's questions, in ContentStamp::contentSince(). Condition 1: an
// answer that nobody has a file is always of that question, and each file
// has its own: the database held, its log beside it free.
void contentSinceAtPace(const fs::path &root)
{
    const fs::path db = root / "stamp" / "m.db";
    const fs::path wal = root / "stamp" / "m.db-wal";
    write(db, "a library");
    write(wal, "its log");
    for (const fs::path &file : {db, wal}) {
        fs::last_write_time(file, fs::file_time_type::clock::now() - 1h);
    }
    FakeClock clock;
    // Held for the first 100 ms, by the database alone.
    Library library({{pathToUtf8(db), clock.now + 100ms}, {pathToUtf8(wal), std::nullopt}});
    // Stamped while nobody has either.
    clock.now += 1h;
    ContentStamp dbStamp = ContentStamp::of(db);
    ContentStamp walStamp = ContentStamp::of(wal);
    clock.now -= 1h;
    library[0].asked = 0;
    library[1].asked = 0;
    const auto now = [](const fs::path &file) { return StickDatabaseStamp::fileStamp(file, 100); };
    QuestionPace pace;
    using Since = ContentStamp::Since;
    check(dbStamp.contentSince(db, now(db), {}, &pace) == Since::Held && library[0].asked == 1,
          "loop 3, condition 1: the database held, asked once");
    check(walStamp.contentSince(wal, now(wal), {}, &pace) == Since::Same && library[1].asked == 1,
          "loop 3, condition 1: its log asked about for itself, not taken from the database's answer");
    for (int pass = 0; pass < 3; ++pass) {
        clock.now += 25ms;
        dbStamp.contentSince(db, now(db), {}, &pace);
        walStamp.contentSince(wal, now(wal), {}, &pace);
    }
    check(library[0].asked == 1, "loop 3: the held database is not asked about again within 200 ms ("
                                     + std::to_string(library[0].asked) + ")");
    check(library[1].asked == 4, "loop 3, condition 1: the free log is asked about every time, never from memory ("
                                     + std::to_string(library[1].asked) + " of 4)");
    // Let go of at 100 ms; at 125 the old answer still says held, and gives
    // Held, never Same.
    clock.now += 50ms;
    check(dbStamp.contentSince(db, now(db), {}, &pace) == Since::Held && library[0].asked == 1,
          "loop 3: let go of within the 200 ms, the old answer gives Held, nothing that would let a step go on");
    pace.askAfresh(pathToUtf8(db));
    check(dbStamp.contentSince(db, now(db), {}, &pace) == Since::Same && library[0].asked == 2,
          "loop 3: asked afresh, free by an answer of that moment");
    clock.now += 10ms;
    dbStamp.contentSince(db, now(db), {}, &pace);
    check(library[0].asked == 3, "loop 3, condition 1: once found free it is asked about every time");
}

// Condition 2: without a pace contentSince asks every time, as before #541,
// and says the same.
void contentSinceWithoutPace(const fs::path &root)
{
    const fs::path db = root / "unpaced" / "m.db";
    write(db, "a library");
    fs::last_write_time(db, fs::file_time_type::clock::now() - 1h);
    FakeClock clock;
    Library library({{pathToUtf8(db), clock.now + 100ms}});
    clock.now += 1h;
    ContentStamp stamp = ContentStamp::of(db);
    clock.now -= 1h;
    library[0].asked = 0;
    using Since = ContentStamp::Since;
    std::vector<Since> said;
    for (int pass = 0; pass < 6; ++pass) {
        said.push_back(stamp.contentSince(db, StickDatabaseStamp::fileStamp(db, 100)));
        clock.now += 25ms;
    }
    check(library[0].asked == 6, "loop 3, condition 2: without a pace every call asks (" + std::to_string(library[0].asked) + " of 6)");
    check(said == std::vector<Since>{Since::Held, Since::Held, Since::Held, Since::Held, Since::Same, Since::Same},
          "loop 3, condition 2: without a pace, held while it is and the same once let go of, at once");
}

// A database with what it last wrote still in its -wal, as Engine DJ leaves
// one while it has it open.
void libraryWithALog(const fs::path &db)
{
    fs::create_directories(db.parent_path());
    const fs::path work = fs::path(db).concat(".work");
    sqlite3 *handle = nullptr;
    sqlite3_open(pathToUtf8(work).c_str(), &handle);
    sqlite3_exec(handle,
                 "PRAGMA journal_mode = WAL; PRAGMA wal_autocheckpoint = 0; CREATE TABLE t (x TEXT);"
                 "INSERT INTO t VALUES ('one'), ('two'), ('three');",
                 nullptr, nullptr, nullptr);
    for (const std::string &part : {std::string(), std::string("-wal")}) {
        fs::copy_file(fs::path(work).concat(part), fs::path(db).concat(part), fs::copy_options::overwrite_existing);
    }
    sqlite3_close(handle);
    std::error_code ec;
    for (const std::string &part : {std::string(), std::string("-wal"), std::string("-shm")}) {
        fs::remove(fs::path(work).concat(part), ec);
    }
}

// Loop 3, the put-back's wait: another program has the database for 1 s,
// its log free. Condition 3: the pass that goes on to let SQLite at the
// database asks everything in that pass, at that moment; and the replace's
// own question after it asks again.
void putBackWaitAtPace(const fs::path &root)
{
    const fs::path db = root / "put-back" / "m.db";
    libraryWithALog(db);
    const fs::path wal = fs::path(db).concat("-wal");
    check(sidecarHasContent(wal), "loop 3: the library has a log to settle");
    FakeClock clock;
    const PaceClock::time_point began = clock.now;
    Library library({{pathToUtf8(db), began + 1000ms}, {pathToUtf8(wal), std::nullopt}});
    struct AtOpen
    {
        bool reached = false;
        PaceClock::time_point at{};
        int dbAsked = 0;
        int walAsked = 0;
        PaceClock::time_point dbLast{};
        PaceClock::time_point walLast{};
    } atOpen;
    setSettleForPutBackHooksForTesting({}, {}, false, [&](const std::string &) {
        atOpen = {true, clock.now, library[0].asked, library[1].asked, library[0].lastAsked, library[1].lastAsked};
    });
    DatabasePutBack putBack;
    putBack.target = db;
    putBack.stickGone = [] { return false; };
    putBack.writeTo = [](const std::string &path) {
        write(pathFromUtf8(path), "the older one");
        return true;
    };
    std::string failure;
    std::function<MayReplace()> stillSame;
    const PutBackPrepared prepared = settleForPutBack(putBack, failure, stillSame);
    setSettleForPutBackHooksForTesting({}, {}, false);
    check(prepared == PutBackPrepared::Ready, "loop 3: settled in place once let go of: " + failure);
    check(atOpen.reached && atOpen.at - began == 1000ms, "loop 3: SQLite let at it once let go of, at 1 s");
    check(atOpen.reached && atOpen.dbLast == atOpen.at && atOpen.walLast == atOpen.at,
          "loop 3, condition 3: the pass that goes on asked about the database and its log at that moment");
    // The first look (1), the wait's at once and every 200 ms to 1 s (6).
    check(atOpen.dbAsked >= 6 && atOpen.dbAsked <= 8,
          "loop 3: the held database asked about " + std::to_string(atOpen.dbAsked) + " times in 1 s, at once and every 200 ms");
    check(atOpen.walAsked >= 41, "loop 3, condition 1: its free log asked about in every pass ("
                                     + std::to_string(atOpen.walAsked) + ")");
    const int before = library[0].asked;
    const MayReplace may = stillSame ? stillSame() : MayReplace::NotNow;
    check(may == MayReplace::Yes && library[0].asked > before,
          "loop 3, condition 3: the replace's own question asks afresh, and may go on");
}

// On a busy computer, what this is for, a question can itself take 200 ms.
// The held answer is kept for 200 ms from when it came, not from when it
// was asked: counted from the asking it would be used up on arrival, and
// every look would ask again.
void slowQuestions(const fs::path &root)
{
    FakeClock clock;
    QuestionPace pace;
    int asked = 0;
    const auto slowAsk = [&] {
        ++asked;
        clock.now += 200ms;  // the question takes 200 ms
        return true;
    };
    int fromMemory = 0;
    for (int i = 0; i < 12; ++i) {
        pace.held("m.db", slowAsk);
        fromMemory += pace.lastFromMemory() ? 1 : 0;
        clock.now += 25ms;
    }
    // Asked at 0 (the answer at 200), kept at 225 to 375, asked at 400 (the
    // answer at 600), kept at 625 to 675. Counted from the asking, every look
    // asks.
    check(asked == 2 && fromMemory == 10, "slow questions: a held answer is kept from when it came, asked "
                                             + std::to_string(asked) + " times in 12 looks, " + std::to_string(fromMemory)
                                             + " from memory");
    // The same for the whole answer (contentSince()'s): asked again right
    // after a slow one, as the second look of SinceLooked::ask() does, it is
    // not asked twice.
    const fs::path db = root / "slow" / "m.db";
    write(db, "a library");
    Library library({{pathToUtf8(db), clock.now + 1h}});
    whoHasOpenForTesting() = [&library](const std::string &path) -> std::optional<FileHolders> {
        if (path != library[0].path) {
            return std::nullopt;
        }
        ++library[0].asked;
        paceClockForTesting().sleepFor(200ms);  // the question takes 200 ms
        return FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
    };
    QuestionPace whole;
    whole.holders(pathToUtf8(db));
    const FileHolders again = whole.holders(pathToUtf8(db));
    check(library[0].asked == 1 && again.answer == FileHolders::Answer::Others && whole.lastFromMemory(),
          "slow questions: the second look right after a slow answer keeps it (" + std::to_string(library[0].asked) + " asked)");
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
    contentSinceAtPace(root);
    contentSinceWithoutPace(root);
    putBackWaitAtPace(root);
    slowQuestions(root);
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
