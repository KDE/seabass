// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 9: the readers of the libraries on a stick whose folder is gone (#285, #198).
//
// A page that opens a library reads it from the stick; a stick that was pulled has no folder any more. Each
// reader of a stick's library (rekordbox's export.pdb, Device Library Plus, Engine's m.db) is run on a stick
// that reads whole, and then on the same stick with its folder renamed away: it must return within seconds,
// with an error that names what went wrong, never an empty library, never wait, and never find the library of the
// stick that is not there. Run on a thread of its own, so a reader that never comes back fails the test
// instead of ending it.

#include <cassert>
#include <cstdlib>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <string>

#include "domain/track.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "scratch_path.hpp"

#ifndef SEABASS_SOURCE_DIR
#error "SEABASS_SOURCE_DIR must name the project's source folder"
#endif

namespace fs = std::filesystem;
using seabass::pathToUtf8;

namespace
{
struct Reading
{
    bool returned = false;
    bool threw = false;
    std::string why;
    std::size_t tracks = 0;
    long long milliseconds = 0;
};

// Runs `read` on a thread of its own; waits up to `patience` for it. A stick that is gone is read in ten seconds at
// most; one that is there is only waited for long enough to tell a slow reader (rekordbox's export.pdb takes ten
// seconds and more on a Windows laptop) from one that never comes back.
template <typename Read>
Reading timed(Read read, std::chrono::seconds patience = std::chrono::seconds(10))
{
    Reading reading;
    const auto started = std::chrono::steady_clock::now();
    auto future = std::async(std::launch::async, [read]() -> Reading {
        Reading made;
        try {
            made.tracks = read();
        } catch (const std::exception &e) {
            made.threw = true;
            made.why = e.what();
        }
        made.returned = true;
        return made;
    });
    if (future.wait_for(patience) != std::future_status::ready) {
        // A reader that never comes back cannot be waited for (the state of an async future blocks the thread
        // that drops it): the test says so and ends at once, so a second one cannot make it hang.
        std::cerr << "FAIL: a reader did not come back in ten seconds\n";
        std::_Exit(1);
    }
    reading = future.get();
    reading.milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    return reading;
}
}  // namespace

int main()
{
    const fs::path fixtures = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library";
    const fs::path root = seabass::testing::scratchRoot() / "seabass_pulled_readers";
    const fs::path stick = root / "stick";
    const fs::path away = root / "stick.gone";
    fs::remove_all(root);
    fs::create_directories(stick);
    fs::copy(fixtures / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixtures / "engine", stick / "Engine Library", fs::copy_options::recursive);

    const std::string pioneer = pathToUtf8(stick / "PIONEER");
    const std::string engine = pathToUtf8(stick / "Engine Library");
    struct Named
    {
        const char *name;
        std::function<std::size_t()> read;
    };
    const Named readers[] = {
        {"export.pdb (rekordbox)", [&] { return seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll().size(); }},
        {"exportLibrary.db (Device Library Plus)", [&] { return seabass::infrastructure::onelibrary::OneLibraryReader(pioneer).readAll().size(); }},
        {"m.db (Engine)", [&] { return seabass::infrastructure::engine::LibdjinteropEngineReader(engine).readAll().size(); }},
    };

    for (const Named &reader : readers) {
        const Reading whole = timed(reader.read, std::chrono::seconds(120));
        assert(whole.returned && !whole.threw && whole.tracks > 0 && "the reader reads a stick that is there");
        std::cout << reader.name << ": " << whole.tracks << " tracks in " << whole.milliseconds << " ms\n";
    }

    std::error_code ec;
    fs::rename(stick, away, ec);
    assert(!ec);
    int problems = 0;
    for (const Named &reader : readers) {
        const Reading gone = timed(reader.read);
        if (!gone.returned) {
            ++problems;
            std::cerr << reader.name << ": the reader did not come back in ten seconds from a stick that is gone\n";
            continue;
        }
        if (gone.tracks > 0) {
            ++problems;
            std::cerr << reader.name << ": found " << gone.tracks << " tracks on a stick that is gone\n";
        }
        // The contract: a stick that is gone is told, not read as an empty library.
        if (!gone.threw) {
            ++problems;
            std::cerr << reader.name << ": read a stick that is gone as an empty library, with no error\n";
        } else if (gone.why.empty()) {
            ++problems;
            std::cerr << reader.name << ": threw with no word of why\n";
        }
        if (fs::exists(stick, ec)) {
            ++problems;
            std::cerr << reader.name << ": made " << pathToUtf8(stick) << " where the stick was\n";
            fs::remove_all(stick, ec);
        }
        std::cout << reader.name << ": a stick that is gone: " << (gone.threw ? "error \"" + gone.why + "\"" : std::string("nothing"))
                  << " in " << gone.milliseconds << " ms\n";
        if (gone.milliseconds > 5000) {
            ++problems;
            std::cerr << reader.name << ": took " << gone.milliseconds << " ms\n";
        }
    }
    fs::rename(away, stick, ec);
    assert(problems == 0 && "a reader of a library whose stick is gone returns at once, calmly, and finds nothing");
    std::cout << "pulled_readers: the readers of a gone stick return at once with an error\n";
    return 0;
}
