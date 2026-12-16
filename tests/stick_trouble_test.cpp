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
    check(said(readOnly, {{Now - Day, Event::Repaired}}) == StickTrouble::ProbablyWornOut,
          "read-only again a day after a repair");
    check(said(readOnly, {{Now - 90 * Day, Event::Repaired}}) == StickTrouble::CheckFileSystem,
          "read-only again months after one: pulled once more, as far as anybody can tell");
    check(said(writable, {{Now - Day, Event::Repaired}}) == StickTrouble::None, "repaired, and it takes writes");
    check(said(writable, {{Now - 2 * Day, Event::RepairFailed}}) == StickTrouble::None,
          "a repair that failed, on a stick that takes writes again (formatted since)");
    check(said(readOnly, {{Now - Day, Event::Repaired}, {Now - 200 * Day, Event::RepairFailed}})
              == StickTrouble::ProbablyWornOut,
          "notes out of order");

    check(said(writable, {{Now - Day, Event::WriteError}}) == StickTrouble::ProbablyWornOut,
          "a write error of the device is said though the stick takes writes now");
    check(said(writable, {{Now - Day, Event::WriteError}, {Now, Event::Repaired}}) == StickTrouble::ProbablyWornOut,
          "and a repair does not take it back");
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
