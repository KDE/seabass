// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A write to OneLibrary waits for another connection that is writing for a
// moment; it is not refused at once with "database is locked". Engine's
// half is engine_write_waits_test: SQLite's and SQLCipher's headers do not
// go into one file.

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "fixture_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::onelibrary;

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: onelibrary_write_waits_test <anonymized_library fixture>\n";
        return 2;
    }
    const fs::path scratch = testing::scratchRoot() / "seabass_onelibrary_write_waits_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path pioneer = scratch / "PIONEER";
    testing::copyPioneerFixture(pathFromUtf8(argv[1]) / "rekordbox", pioneer, ec);
    if (ec) {
        std::cerr << "the fixture was not copied: " << ec.message() << "\n";
        return 1;
    }
    const std::string root = pathToUtf8(pioneer);
    const std::string file = OneLibraryCueWriter::dbPathFor(root);

    SqlCipherLibrary lib;
    auto other = std::make_unique<SqlCipherDb>(lib, file, /*readOnly=*/false);
    other->exec(oneLibraryKeyPragma(file));
    other->exec("BEGIN IMMEDIATE;");
    std::thread release([&other] {
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        other->exec("ROLLBACK;");
        other.reset();
    });
    std::string error;
    int deleted = 0;
    try {
        deleted = OneLibraryCueWriter(root).deletePlaylist("Playlist 001");
    } catch (const std::exception &e) {
        error = e.what();
    }
    release.join();
    if (deleted <= 0) {
        fs::remove_all(scratch, ec);
        std::cerr << "FAIL: the playlist was not deleted: " << (error.empty() ? "not there" : error) << "\n";
        return 1;
    }

    // #402: while a restore (or a backup) has the stick, OneLibrary is not
    // opened for writing, and the refusal says why; a read still opens.
    {
        const auto job = infrastructure::StickJobGate::instance().hold(scratch, "restore");
        std::string refused;
        try {
            SqlCipherDb writer(lib, file, /*readOnly=*/false);
        } catch (const std::exception &e) {
            refused = e.what();
        }
        if (refused.find("Seabass is restoring a backup to this stick right now") == std::string::npos) {
            fs::remove_all(scratch, ec);
            std::cerr << "FAIL: an open for writing during a restore gave: \"" << refused << "\"\n";
            return 1;
        }
        try {
            SqlCipherDb reader(lib, file, /*readOnly=*/true);
        } catch (const std::exception &e) {
            fs::remove_all(scratch, ec);
            std::cerr << "FAIL: a read was refused too: " << e.what() << "\n";
            return 1;
        }
    }
    fs::remove_all(scratch, ec);
    std::cout << "all passed\n";
    return 0;
}
