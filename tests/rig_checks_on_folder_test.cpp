// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Runs one of the rig's read checks, rig_file_failure (X3) or
// rig_moved_file (X5), against a folder laid out as a stick: a copy of a
// fixture with one of its tracks' audio files planted.
//
//   rig_checks_on_folder_test <fixture> <rig tool> [decoy]
//
// "decoy" also plants a file with the track's name and another size, which
// rig_moved_file must not take for the moved one.

#include <QCoreApplication>
#include <QProcess>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "application/use_cases/scan_library.hpp"
#include "fixture_copy.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "hang_limit.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;

namespace
{

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(EXIT_FAILURE);
}

void plant(const fs::path &file, std::uint64_t bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << 'a';
    fs::resize_file(file, bytes);
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        fail("usage: rig_checks_on_folder_test <fixture> <rig tool> [decoy]");
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const bool decoy = argc > 3 && std::string(argv[3]) == "decoy";

    const fs::path root = testing::scratchRoot() / "seabass_rig_checks_on_folder_test";
    fs::remove_all(root);
    fs::create_directories(root / "Contents");
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "rekordbox", root / "PIONEER", ec);
    if (ec) {
        fail("could not copy the fixture: " + ec.message());
    }
    fs::copy(fixture / "engine", root / "Engine Library", fs::copy_options::recursive);

    // In the order rig_moved_file goes through the catalogs, so the row
    // planted is the one it moves.
    infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(root / "PIONEER"));
    infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(root / "Engine Library"));
    infrastructure::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(root / "PIONEER"));
    std::vector<domain::Track> rows = application::ScanLibrary(rekordbox).execute();
    for (auto &more : {application::ScanLibrary(engine).execute(), application::ScanLibrary(oneLibrary).execute()}) {
        rows.insert(rows.end(), more.begin(), more.end());
    }
    fs::path audio;
    std::uint64_t bytes = 0;
    for (const domain::Track &track : rows) {
        if (track.streamingSource.empty() && !track.filePath.empty() && track.catalogFileBytes > 0) {
            audio = pathFromUtf8(track.filePath);
            bytes = track.catalogFileBytes;
            std::cout << "planting " << track.filePath << " (" << track.format << ", " << bytes << " bytes)\n";
            break;
        }
    }
    if (audio.empty() || pathToUtf8(audio).rfind(pathToUtf8(root), 0) != 0) {
        fail("the fixture has no track with a recorded size to plant");
    }
    plant(audio, bytes);

    QStringList arguments{QString::fromStdString(pathToUtf8(root))};
    if (decoy) {
        const fs::path other = root / "Contents" / "another folder" / audio.filename();
        plant(other, bytes + 1);
        arguments << QStringLiteral("--decoy") << QString::fromStdString(pathToUtf8(other));
    }
    QProcess tool;
    tool.setProcessChannelMode(QProcess::ForwardedChannels);
    tool.start(QString::fromUtf8(argv[2]), arguments);
    if (!tool.waitForFinished(seabass::tests::HangLimitMs)) {
        fail("the tool did not finish: " + tool.errorString().toStdString());
    }
    if (tool.exitStatus() != QProcess::NormalExit || tool.exitCode() != 0) {
        fail("the tool's check failed, exit " + std::to_string(tool.exitCode()));
    }
    return EXIT_SUCCESS;
}
