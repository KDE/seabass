// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A stick that cannot be written to (#364): what is said of it, from what
// the system says now and what went wrong before, and the notes kept on
// this computer.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "domain/stick_trouble.hpp"
#include "infrastructure/local/stick_trouble_history.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using domain::StickTrouble;
using Event = domain::StickTroubleNote::Event;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

}  // namespace

int main()
{
    constexpr std::int64_t Now = 1'800'000'000;
    constexpr std::int64_t Day = 24 * 3600;
    const domain::StickWriteState writable{false, false, false};
    const domain::StickWriteState readOnly{true, false, false};
    const auto said = [&](const domain::StickWriteState &state, const std::vector<domain::StickTroubleNote> &notes) {
        return domain::stickTroubleFor(state, notes, Now);
    };

    check(said(writable, {}) == StickTrouble::None, "a stick that takes writes: nothing");
    check(said(readOnly, {}) == StickTrouble::CheckFileSystem, "read-only, nothing else: the file system first");
    check(said({true, std::nullopt, false}, {}) == StickTrouble::CheckFileSystem,
          "a system that does not tell device from file system is no proof of a worn stick");
    check(said({true, true, false}, {}) == StickTrouble::ProbablyWornOut, "the stick itself refuses writes: worn out");
    check(said({true, true, true}, {}) == StickTrouble::WriteProtectSwitch, "an SD card that does: its switch");

    check(said(readOnly, {{Now - Day, Event::RepairFailed}}) == StickTrouble::ProbablyWornOut, "the repair failed");
    check(said(readOnly, {{Now - Day, Event::Repaired}}) == StickTrouble::CheckFileSystem,
          "read-only once more after a repair: pulled early again is no wear");
    check(said(readOnly, {{Now - 9 * Day, Event::Repaired}, {Now - Day, Event::Repaired}})
              == StickTrouble::ProbablyWornOut,
          "read-only again after two repairs in a month");
    check(said(readOnly, {{Now - 90 * Day, Event::Repaired}, {Now - Day, Event::Repaired}})
              == StickTrouble::CheckFileSystem,
          "two repairs, months apart");
    check(said(readOnly, {{Now - 2 * Day, Event::RepairFailed}, {Now - Day, Event::Repaired}})
              == StickTrouble::CheckFileSystem,
          "a later repair that worked takes back the one that failed");
    check(said(readOnly, {{Now - Day, Event::Repaired}, {Now - 2 * Day, Event::RepairFailed}})
              == StickTrouble::CheckFileSystem,
          "by their times, whatever their order");
    check(said(writable, {{Now - Day, Event::Repaired}, {Now, Event::Repaired}}) == StickTrouble::None,
          "repaired, and it takes writes");
    check(said(writable, {{Now - 2 * Day, Event::RepairFailed}}) == StickTrouble::None,
          "a repair that failed, on a stick that takes writes again (formatted since)");

    const std::vector<domain::StickTroubleNote> twice{{Now - 9 * Day, Event::WriteError}, {Now - 5 * Day, Event::WriteError}};
    const auto withClean = [&](int saves) {
        auto notes = twice;
        for (int i = 0; i < saves; ++i) {
            notes.push_back({Now - 4 * Day + i * Day, Event::CleanSave});
        }
        return notes;
    };
    check(said(writable, {{Now - Day, Event::WriteError}}) == StickTrouble::None,
          "one write error can be a loose plug: nothing is held against the stick");
    check(said(readOnly, {{Now - Day, Event::WriteError}}) == StickTrouble::CheckFileSystem, "read-only after it neither");
    check(said(writable, twice) == StickTrouble::ProbablyWornOut, "two are a stick going, though it takes writes now");
    check(said(writable, withClean(1)) == StickTrouble::ProbablyWornOut, "one clean save does not clear that");
    check(said(writable, withClean(3)) == StickTrouble::None, "three do");
    auto sameDay = twice;
    for (int i = 0; i < 5; ++i) {
        sameDay.push_back({Now - 4 * Day + i * 600, Event::CleanSave});
    }
    check(said(writable, sameDay) == StickTrouble::ProbablyWornOut, "but not all on one day");
    check(domain::standingWriteErrors(twice, Now) == 2 && domain::standingWriteErrors(withClean(3), Now) == 0
              && domain::standingWriteErrors(twice, Now + 300 * Day) == 0,
          "errors stand until they are let go or too old");
    auto ahead = withClean(3);
    ahead.push_back({Now + 9 * Day, Event::WriteError});
    ahead.push_back({Now + 10 * Day, Event::WriteError});
    check(said(writable, ahead) == StickTrouble::None, "notes from a clock that was ahead say nothing");
    auto between = withClean(2);
    between.push_back({Now - Day, Event::WriteError});
    between.push_back({Now - Day / 2, Event::CleanSave});
    check(said(writable, between) == StickTrouble::ProbablyWornOut, "three with another error between them do not");
    check(said(writable, {{Now - 200 * Day, Event::WriteError}, {Now - Day, Event::WriteError}}) == StickTrouble::None,
          "an error of long ago no longer counts");
    check(said(writable, {{Now, Event::ReadError}}) == StickTrouble::None, "one read error can be one bad spot");
    check(said(writable, {{Now, Event::ReadError}, {Now, Event::ReadError}}) == StickTrouble::ProbablyWornOut,
          "two are a stick going");

    const fs::path dir = seabass::testing::scratchRoot() / "seabass_stick_trouble_test";
    fs::remove_all(dir);
    const fs::path file = dir / "stick-trouble-history.tsv";
    {
        infrastructure::local::StickTroubleHistory history(file);
        check(history.forStick("a").empty(), "no file: no notes");
        history.append("a", {Now, Event::RepairFailed});
        history.append("b\tb", {Now, Event::WriteError});
        history.append("", {Now, Event::WriteError});
        check(history.forStick("a") == std::vector<domain::StickTroubleNote>{{Now, Event::RepairFailed}}
                  && history.forStick("b\tb").size() == 1 && history.forStick("").empty(),
              "each stick has its own, one without a name none");
    }
    std::ofstream(file, std::ios::binary | std::ios::app) << "1\ta\tsomething-newer\nnot a line of ours\n";
    {
        // A stick that fails once in every session, with saves that go well
        // between: each failure counts, and the good saves of a day as one.
        const fs::path sessions = dir / "sessions.tsv";
        infrastructure::local::StickTroubleHistory history(sessions);
        history.append("s", {Now, Event::WriteError});
        for (int i = 1; i <= 4; ++i) {
            history.append("s", {Now + i * 300, Event::CleanSave});
        }
        check(history.forStick("s").size() == 2, "the good saves of a day are one note");
        history.append("s", {Now + 1800, Event::WriteError});
        history.append("s", {Now + 1805, Event::WriteError});
        check(history.forStick("s").size() == 3, "an error after a good save is one of its own, within the hour too");
        check(domain::stickTroubleFor({}, history.forStick("s"), Now + 1900) == StickTrouble::ProbablyWornOut,
              "and the second is a stick going");
        history.append("s", {Now + 2000, Event::CleanSave});
        check(history.forStick("s").size() == 4, "a good save after an error is noted the same day");
    }

    {
        infrastructure::local::StickTroubleHistory history(file);
        for (int i = 0; i < 25; ++i) {
            history.append("a", {Now + i * 3600, Event::ReadError});
            history.append("a", {Now + i * 3600 + 5, Event::ReadError});
        }
        const auto notes = history.forStick("a");
        check(notes.size() == 21 && notes.front().event == Event::RepairFailed && notes.back().atUnix == Now + 24 * 3600
                  && notes[1].atUnix == Now + 5 * 3600,
              "errors seconds apart are one, the newest of a kind are kept, the failed repair is not pushed out (" + std::to_string(notes.size()) + ")");
        std::ifstream in(file, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(text.find("something-newer") != std::string::npos && text.find("not a line of ours") != std::string::npos,
              "lines of a newer version stay");
    }
    // A history that cannot be read is not written over.
    fs::remove(file);
    fs::create_directories(file / "in the way");
    bool threw = false;
    try {
        infrastructure::local::StickTroubleHistory(file).append("a", {Now, Event::WriteError});
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw && fs::exists(file / "in the way"), "a history that cannot be read is said, not replaced");

    fs::remove_all(dir);
    std::cout << (failures ? "stick_trouble_test: FAILED\n" : "stick_trouble_test: OK\n");
    return failures ? 1 : 0;
}
