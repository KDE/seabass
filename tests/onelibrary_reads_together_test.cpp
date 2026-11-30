// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Reads of OneLibrary at the same moment all get their rows.
//
// Every read of exportLibrary.db opens the one read copy the reads share
// (database_read_copy.hpp), a WAL-mode database. The first connection to
// a fresh copy recovers its write-ahead log under a lock, and a second
// read that opened in that moment was refused at once with "database is
// locked": the track details pane reads the catalogs when a save has
// finished, a fresh copy then, and anything else reading at that moment
// could lose. Seen as track_edit_controller_test aborting once in a full
// suite run.
//
// The same rounds found a second fault, on a newer SQLCipher: each read
// loads the library for itself, and two that start it together could
// have one refused its key before the library was ready
// (sqlcipher_dyn.cpp, libraryStartLock). That fault can only show on a
// SQLCipher that starts itself in SQLite's extra-init hook (4.19 does,
// 4.5 does not), and then in about one run in ten: of the CI lanes only
// openSUSE's has such a library, so a green run elsewhere says nothing
// about it.
//
// So, on a copy of the anonymized fixture: forget the read copy, let
// eight threads read the content rows from the same starting line, and
// ask that each returns what one read alone returns. Many rounds and
// eight readers, because a round only shows the fault when two opens
// overlap: without the wait a read-only connection is given, 7 to 13 of
// the 60 rounds failed in each of six runs; with two readers it was 1
// round in 180. Each round must have made exactly one copy: readers with
// a copy each, or a copy kept from the round before, would never meet and
// the test would pass having tested nothing.

#include <barrier>
#include <cassert>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "fixture_copy.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::StickReadSnapshots;
using seabass::infrastructure::onelibrary::OneLibraryContentRow;
using seabass::infrastructure::onelibrary::oneLibraryContentRows;

namespace
{
struct Answer
{
    std::vector<OneLibraryContentRow> rows;
    std::string error;
};

bool sameRows(const std::vector<OneLibraryContentRow> &a, const std::vector<OneLibraryContentRow> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].path != b[i].path || a[i].comment != b[i].comment) {
            return false;
        }
    }
    return true;
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: onelibrary_reads_together_test <anonymized_library fixture>\n";
        return 2;
    }
    const fs::path fixture = seabass::pathFromUtf8(argv[1]) / "rekordbox";
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_onelibrary_reads_together_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path pioneer = scratch / "PIONEER";
    seabass::testing::copyPioneerFixture(fixture, pioneer, ec);
    assert(!ec && "the fixture was copied");
    const std::string root = seabass::pathToUtf8(pioneer);

    const std::vector<OneLibraryContentRow> alone = oneLibraryContentRows(root);
    assert(!alone.empty() && "the fixture has content rows");

    constexpr int Rounds = 60;
    constexpr int Readers = 8;
    int failedRounds = 0;
    // Every kind of refusal with how often it came: "database is locked"
    // is the read copy's fault this was written for, a refused PRAGMA key
    // is SQLCipher started by two threads at once (sqlcipher_dyn.cpp), and
    // the two must not be taken for each other from a CI log.
    std::map<std::string, int> errors;
    for (int round = 0; round < Rounds; ++round) {
        // The next read makes a fresh copy, as the first read after a save does.
        StickReadSnapshots::instance().forget();
        const std::uint64_t copiesBefore = seabass::infrastructure::readCopiesMade().load();
        std::barrier startingLine(Readers);
        std::vector<Answer> answers(Readers);
        std::vector<std::thread> readers;
        for (int reader = 0; reader < Readers; ++reader) {
            readers.emplace_back([&, reader] {
                startingLine.arrive_and_wait();
                try {
                    answers[reader].rows = oneLibraryContentRows(root);
                } catch (const std::exception &e) {
                    answers[reader].error = e.what();
                } catch (...) {
                    answers[reader].error = "unknown error";
                }
            });
        }
        for (std::thread &reader : readers) {
            reader.join();
        }
        assert(seabass::infrastructure::readCopiesMade().load() == copiesBefore + 1
               && "the readers of a round share one fresh copy");
        bool failed = false;
        for (const Answer &answer : answers) {
            if (!answer.error.empty()) {
                failed = true;
                ++errors[answer.error];
            } else {
                assert(sameRows(answer.rows, alone) && "a read beside another returns what a read alone returns");
            }
        }
        failedRounds += failed ? 1 : 0;
    }
    StickReadSnapshots::instance().forget();
    fs::remove_all(scratch, ec);
    if (failedRounds != 0) {
        std::cerr << failedRounds << " of " << Rounds << " rounds had a read fail beside another:\n";
        for (const auto &[error, count] : errors) {
            std::cerr << "  " << count << " x " << error << "\n";
        }
        return 1;
    }
    std::cout << Readers << " reads of OneLibrary at once, " << Rounds << " fresh copies: all answered every time OK\n";
    return 0;
}
