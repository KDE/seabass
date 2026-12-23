// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on a track whose file cannot be looked at: the track is
// not listed as missing, so nothing offers to remove it, and the file is
// named as not checked.

#include "engine_change_fixture.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "unlookable.hpp"

#include <QAbstractItemModel>
#include <QGuiApplication>
#include <QTest>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>

using seabass::gui::LibraryConsistencyController;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failed;
    }
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_unchecked_file");

    LibraryConsistencyController health;
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), {}, {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };

    // The fixture has no audio, so every track is listed as missing.
    scan();
    const int before = health.property("issues").value<QAbstractItemModel *>()->rowCount();
    require(before > 1, "the fixture's tracks are listed");

    // The rows listed for one file: one per library that names it.
    const auto naming = [&](const std::string &path) {
        const auto *rows = health.property("issues").value<QAbstractItemModel *>();
        int found = 0;
        for (int i = 0; i < rows->rowCount(); ++i) {
            const auto broken = rows->index(i, 0).data(seabass::gui::LibraryConsistencyIssueListModel::BrokenTracksRole);
            for (const auto &track : broken.toList()) {
                if (track.toMap().value(QStringLiteral("filePath")).toString() == QString::fromStdString(path)) {
                    ++found;
                    break;
                }
            }
        }
        return found;
    };

    std::map<std::string, int> paths;
    for (const auto &track :
         seabass::infrastructure::rekordbox::KaitaiRekordboxReader(seabass::pathToUtf8(stick.pioneer)).readAll()) {
        if (!track.filePath.empty() && track.streamingSource.empty()) {
            ++paths[track.filePath];
        }
    }
    std::string chosen;
    for (const auto &[path, rows] : paths) {
        if (rows == 1) {
            chosen = path;
            break;
        }
    }
    require(!chosen.empty(), "a path that one row names");
    const int named = naming(chosen);
    require(named >= 1, "the chosen file's track is listed");
    const auto file = seabass::pathFromUtf8(chosen);
    std::filesystem::create_directories(file.parent_path());
    if (!seabass::testing::makeUnlookable(file)) {
        return EXIT_SUCCESS;
    }

    scan();
    const int after = health.property("issues").value<QAbstractItemModel *>()->rowCount();
    check(naming(chosen) == 0 && after == before - named,
          "the file's rows are not listed as missing: " + std::to_string(before) + " before, " + std::to_string(after)
              + " after, " + std::to_string(named) + " named it");
    const QStringList unchecked = health.property("uncheckedFiles").toStringList();
    check(unchecked.size() == 1 && unchecked.value(0).startsWith(QString::fromStdString(chosen) + QStringLiteral(" (")),
          "the file is named as not checked, with why: " + unchecked.join(QStringLiteral("; ")).toStdString());

    std::filesystem::remove(file);
    scan();
    check(health.property("uncheckedFiles").toStringList().isEmpty(), "a new scan starts over");

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
