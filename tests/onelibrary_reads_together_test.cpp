// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Reads of OneLibrary at the same moment all get their rows.
//
// exportLibrary.db is a WAL-mode database. Two faults met reads that
// began together, and this test is for both:
//
//   - The first connection to a database whose -shm is not there yet
//     recovers its write-ahead log under a lock, and a second read that
//     opened in that moment was refused at once with "database is
//     locked", because a read-only connection set no busy timeout
//     (SqlCipherDb::ReadBusyTimeoutMs).
//   - Each read loads the SQLCipher library for itself, and on a newer
//     SQLCipher two reads that started it together could have one
//     refused its key before the library was ready (#174;
//     sqlcipher_dyn.cpp, libraryStartLock).
//
// So, on a copy of the anonymized fixture: take the -shm away, let eight
// threads count the content rows from the same starting line, each
// through a library and a connection of its own, and ask that each
// returns what one read alone returns. Many rounds and eight readers,
// because a round only shows a fault when two opens overlap.

#include <barrier>
#include <cassert>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "fixture_copy.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
using seabass::infrastructure::onelibrary::SqlCipherDb;
using seabass::infrastructure::onelibrary::SqlCipherLibrary;
using seabass::infrastructure::onelibrary::SqlCipherStatement;
using seabass::infrastructure::onelibrary::deriveOneLibraryKey;

namespace
{
struct Answer
{
    std::int64_t rows = -1;
    std::string error;
};

// One read as the readers make it: a library of its own, a read-only
// connection, the key, a statement.
std::int64_t contentRows(const std::string &dbPath)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
    db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
    SqlCipherStatement count(db, "SELECT count(*) FROM content WHERE path IS NOT NULL");
    if (!count.step()) {
        throw std::runtime_error("the count gave no row");
    }
    return count.columnInt64(0);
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
    const std::string dbPath = OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(pioneer));
    fs::path shm = seabass::pathFromUtf8(dbPath);
    shm += "-shm";

    const std::int64_t alone = contentRows(dbPath);
    assert(alone > 0 && "the fixture has content rows");

    constexpr int Rounds = 60;
    constexpr int Readers = 8;
    int failedRounds = 0;
    // Every kind of refusal with how often it came: "database is locked"
    // and a refused PRAGMA key are two faults, and must not be taken for
    // each other from a CI log.
    std::map<std::string, int> errors;
    for (int round = 0; round < Rounds; ++round) {
        // No connection is open here, so the -shm is nobody's: without
        // it the next connection has the log to recover, as the first
        // read of a stick has.
        fs::remove(shm, ec);
        std::barrier startingLine(Readers);
        std::vector<Answer> answers(Readers);
        std::vector<std::thread> readers;
        for (int reader = 0; reader < Readers; ++reader) {
            readers.emplace_back([&, reader] {
                startingLine.arrive_and_wait();
                try {
                    answers[reader].rows = contentRows(dbPath);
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
        bool failed = false;
        for (const Answer &answer : answers) {
            if (!answer.error.empty()) {
                failed = true;
                ++errors[answer.error];
            } else {
                assert(answer.rows == alone && "a read beside another returns what a read alone returns");
            }
        }
        failedRounds += failed ? 1 : 0;
    }
    fs::remove_all(scratch, ec);
    if (failedRounds != 0) {
        std::cerr << failedRounds << " of " << Rounds << " rounds had a read fail beside another:\n";
        for (const auto &[error, count] : errors) {
            std::cerr << "  " << count << " x " << error << "\n";
        }
        return 1;
    }
    std::cout << Readers << " reads of OneLibrary at once, " << Rounds << " rounds: all answered every time OK\n";
    return 0;
}
