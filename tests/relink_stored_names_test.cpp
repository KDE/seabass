// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Pointing OneLibrary and Engine at a moved file with an accented name (#501):
// the libraries get the name the stick stores, not the one a Mac lists, and
// Undo puts the rows back.
//
//   relink_stored_names_test <tests/fixtures/anonymized_library> [<volume>]
//
// Alone, the name is decomposed on the disk while it is listed, and
// sameEntryForTesting answers for macOS. Given a real FAT32 or exFAT volume on
// a Mac (tests/macos_on_volume.sh), it is written composed there and macOS
// lists it.

#include <QCoreApplication>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "domain/moved_files.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/stored_name.hpp"

using namespace seabass;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

const std::string FolderComposed = "Bj\xc3\xb6rk";
const std::string FolderDecomposed = "Bjo\xcc\x88rk";
const std::string NameComposed = "J\xc3\xb3ga.mp3";
const std::string NameDecomposed = "Jo\xcc\x81ga.mp3";

std::vector<domain::Track> rowsOf(const testing::EngineChangeStick &stick, bool engine)
{
    if (engine) {
        return infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll();
    }
    return infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll();
}

domain::Track rowOf(const testing::EngineChangeStick &stick, const domain::Track &row)
{
    for (const domain::Track &now : rowsOf(stick, row.format == "engine")) {
        if (now.sourceId == row.sourceId) {
            return now;
        }
    }
    require(false, row.format + ": the row is still there");
    return {};
}

void run(const testing::EngineChangeStick &stick, bool onVolume)
{
    const fs::path contents = stick.root / "Contents";
    const fs::path stored = contents / pathFromUtf8(FolderComposed) / pathFromUtf8(NameComposed);
    const fs::path written = onVolume ? stored : contents / pathFromUtf8(FolderDecomposed) / pathFromUtf8(NameDecomposed);
    fs::create_directories(written.parent_path());
    std::ofstream(written, std::ios::binary) << "audio bytes";

    if (!onVolume) {
        infrastructure::sameEntryForTesting = [](const fs::path &, const fs::path &) { return true; };
    }
    const auto walked = infrastructure::cleanup::walkAudioFiles(pathToUtf8(contents), application::CancellationToken::none(),
                                                               infrastructure::cleanup::LinkedRoot::Refuse).files;
    infrastructure::sameEntryForTesting = {};
    require(walked.size() == 1, "the look over the stick finds the one file");
    if (!onVolume) {
        // From here on the disk has it as a Mac's stick would.
        fs::rename(contents / pathFromUtf8(FolderDecomposed), contents / pathFromUtf8(FolderComposed));
        fs::rename(contents / pathFromUtf8(FolderComposed) / pathFromUtf8(NameDecomposed), stored);
    }

    domain::Track file;
    file.filePath = walked.front().filePath;
    file.fileSizeBytes = walked.front().fileSizeBytes;
    for (const bool engine : {false, true}) {
        const auto rows = rowsOf(stick, engine);
        require(!rows.empty() && !rows.front().filePath.empty(), "the fixture's library has a track");
        const domain::Track before = rows.front();
        const std::string label = before.format + ": ";
        domain::MovedFileFinding finding;
        finding.expectedPath = before.filePath;
        finding.rows = {before};
        finding.candidates.push_back({file, domain::MovedFileCandidate::Confidence::High, "the same"});

        const auto save = [&](const std::shared_ptr<gui::PendingChange> &change) {
            application::CancellationToken token;
            gui::SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerPath(),
                                 stick.enginePath());
            return gui::runSaveLoop({change}, ctx);
        };
        const auto result =
            save(std::make_shared<gui::RelinkMovedFileChange>(stick.pioneerPath(), stick.enginePath(), finding, file));
        require(result.error.isEmpty() && result.skippedIds.isEmpty(), label + "saved: " + result.error.toStdString());
        const domain::Track now = rowOf(stick, before);
        check(now.filePath == pathToUtf8(stored), label + "the row has the stored path: " + now.filePath);
        check(now.filename == NameComposed, label + "and the stored file name: " + now.filename);

        const auto undone = save(std::make_shared<gui::RestoreBackupsChange>(result.backups));
        check(undone.error.isEmpty(), label + "undone: " + undone.error.toStdString());
        const domain::Track back = rowOf(stick, before);
        check(back.filePath == before.filePath && back.filename == before.filename, label + "Undo puts the row back");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    require(argc == 2 || argc == 3, "usage: relink_stored_names_test <fixture> [<volume>]");
    testing::sandboxSeabassHome(testing::scratchRoot() / "relink_stored_names_home");
    auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "relink_stored_names");
    if (argc == 3) {
        const fs::path volume = argv[2];
        check(infrastructure::listsNamesDecomposed(volume), "the volume is FAT32 or exFAT on a Mac");
        const fs::path root = volume / "stick";
        fs::copy(stick.root, root, fs::copy_options::recursive);
        stick.root = root;
        stick.pioneer = root / "PIONEER";
        stick.engine = root / "Engine Library";
        stick.db = pathToUtf8(stick.engine / "Database2" / "m.db");
    }
    run(stick, argc == 3);
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
