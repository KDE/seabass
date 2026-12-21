// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 8: Clone a stick with the source, or the target, pulled at every progress report of the clone.
//
// A small stick is cloned onto an empty target once to count the reports (the backup stage and the restore
// stage), then again with the source's folder, or the target's, renamed away at the Nth report and put back
// after, as a pull and a replug do. Whatever the pull catches:
//   - the clone returns and does not throw, and says Cloned only when the target holds the source's files;
//   - nothing is made where the pulled stick was;
//   - every file on the target is whole (the source's bytes) or not there, half-written .seabass-restore-tmp
//     files aside;
//   - the same clone asked again once the stick is back finishes, and the target holds every file of the
//     source.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>

#include "application/use_cases/clone_stick.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "stick_fixture.hpp"

#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{
const char *const StickMark = ".test-this-is-the-stick";

std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

std::map<std::string, std::string> filesUnder(const fs::path &root)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return files;
    }
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec) && entry.path().filename() != StickMark) {
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = readAll(entry.path());
        }
    }
    return files;
}

bool endsWith(const std::string &text, const std::string &ending)
{
    return text.size() >= ending.size() && text.compare(text.size() - ending.size(), ending.size(), ending) == 0;
}
}  // namespace

int main()
{
    // The target is a stick to the rule while it holds the mark; the folder a mount point leaves does not.
    seabass::infrastructure::paths::setStickRootRuleForTesting(
        [](const fs::path &folder) { return fs::exists(folder / StickMark); });

    const fs::path root = seabass::testing::scratchRoot() / "seabass_pulled_clone_sweep";
    fs::remove_all(root);
    const fs::path source = root / "source";
    const fs::path target = root / "target";
    const fs::path away = root / "gone";
    const fs::path archive = root / "Seabass Backups" / "SOURCE.zip";

    const auto setUp = [&]() {
        fs::remove_all(root);
        writeFile(source / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
        writeFile(source / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
        writeFile(source / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        createEngineDb(source / "Engine Library" / "Database2" / "m.db");
        fs::create_directories(target);
        std::ofstream(target / StickMark) << "x";
    };
    const auto optionsFor = [&]() {
        CloneStickOptions options;
        options.backup.stickRoot = source;
        options.backup.archivePath = archive;
        options.backup.stickIdentifier = "uuid-source";
        options.backup.stickLabel = "SOURCE";
        options.backup.stickStillThere = [&] { return fs::is_directory(source); };
        options.targetRoot = target;
        options.targetLabel = "SOURCE";
        return options;
    };

    setUp();
    const auto original = filesUnder(source);
    assert(original.size() == 4);

    std::size_t steps = 0;
    {
        CloneStickOptions options = optionsFor();
        options.onProgress = [&](const CloneProgress &) { ++steps; };
        const CloneStickOutcome outcome = CloneStick::execute(options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(filesUnder(target) == original);
    }
    std::cout << "the clone reports progress " << steps << " times\n";
    assert(steps >= 8);

    for (const bool pullTarget : {false, true}) {
        const fs::path &pulled = pullTarget ? target : source;
        const char *style = pullTarget ? "target" : "source";
        std::size_t pulledMid = 0;
        std::size_t problems = 0;
        for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
            setUp();
            std::size_t seen = 0;
            bool taken = false;
            CloneStickOptions options = optionsFor();
            options.onProgress = [&](const CloneProgress &) {
                // Windows will not move a folder something inside it is open in, as it will not eject a busy
                // stick: the pull then happens at the first later report where nothing is held.
                if (!taken && seen++ >= pullAt) {
                    std::error_code ec;
                    fs::rename(pulled, away, ec);
                    taken = !ec;
                }
            };
            CloneStickOutcome first;
            try {
                first = CloneStick::execute(options);
            } catch (const std::exception &e) {
                ++problems;
                std::cerr << style << " pulled at report " << pullAt << ": the clone threw: " << e.what() << "\n";
            }
            std::error_code ec;
            if (taken) {
                if (fs::exists(pulled, ec)) {
                    ++problems;
                    std::cerr << style << " pulled at report " << pullAt << ": the clone made " << pathToUtf8(pulled)
                              << " where the " << style << " was\n";
                    fs::remove_all(pulled, ec);
                }
                fs::rename(away, pulled, ec);
                assert(!ec);
            }
            const bool cloned = first.status == CloneStickOutcome::Status::Cloned;
            if (!cloned) {
                ++pulledMid;
            }
            const auto now = filesUnder(target);
            for (const auto &[name, bytes] : now) {
                if (endsWith(name, ".seabass-restore-tmp")) {
                    continue;
                }
                const auto was = original.find(name);
                if (was == original.end() || was->second != bytes) {
                    ++problems;
                    std::cerr << style << " pulled at report " << pullAt << ": " << name << " on the target is not as the source holds it\n";
                }
            }
            if (cloned && (now != original)) {
                ++problems;
                std::cerr << style << " pulled at report " << pullAt << ": reported Cloned and the target is not the source's files\n";
            }
            // Asked again with both sticks there, the clone finishes.
            CloneStickOutcome again;
            try {
                again = CloneStick::execute(optionsFor());
            } catch (const std::exception &e) {
                ++problems;
                std::cerr << style << " pulled at report " << pullAt << ": the clone asked again threw: " << e.what() << "\n";
                continue;
            }
            if (again.status != CloneStickOutcome::Status::Cloned || filesUnder(target) != original) {
                ++problems;
                std::cerr << style << " pulled at report " << pullAt << ": the clone asked again does not finish with the source's files (status "
                          << static_cast<int>(again.status) << ", " << again.message << ")\n";
            }
        }
        std::cout << style << " pulled: " << pulledMid << " of " << steps + 2 << " pulls caught the clone before it finished\n";
        assert(pulledMid > 0 && "the sweep pulls a stick mid-clone somewhere");
        assert(problems == 0 && "every pull leaves nothing where the stick was, whole files, and a clone that can be finished");
    }
    std::cout << "pulled_clone_sweep: a clone with a stick pulled at every report finishes when the stick is back\n";
    return 0;
}
