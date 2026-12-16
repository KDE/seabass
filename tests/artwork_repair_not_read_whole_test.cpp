// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #296: a Cover Art repair whose images do not read whole (a stick that
// reads short) keeps those tracks on the covers they had and says so in ONE
// counted note, naming the first 20, not a sentence a track; the log names
// every one. A single such image gets a note of its own wording.
//
// On a COPY of tests/fixtures/anonymized_library (tracks 1 to 25 exist).

#include <QCoreApplication>
#include <QString>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "read_stops.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using gui::RepairArtworkChange;
using gui::SaveLoopResult;

namespace
{

void writeFile(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::int64_t rowOf(const testing::EngineChangeStick &stick, std::int64_t track)
{
    return testing::sqlScalar(stick.db, "SELECT albumArtId FROM Track WHERE id = " + std::to_string(track) + ";");
}

// Repairs tracks 1..`tracks` from images under covers/ that all stop after
// two bytes; returns the save.
SaveLoopResult repairShort(const fs::path &fixture, const std::string &name, int tracks,
                           std::vector<std::string> &images, std::vector<std::int64_t> &rowsBefore,
                           testing::EngineChangeStick &stickOut)
{
    stickOut = testing::makeEngineChangeStick(fixture, name);
    const testing::EngineChangeStick &stick = stickOut;
    testing::levelImportCounter(stick);
    const fs::path covers = stick.root / "covers";

    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (std::int64_t track = 1; track <= tracks; ++track) {
        const fs::path image = covers / ("t" + std::to_string(track) + ".jpg");
        writeFile(image, std::string("\xFF\xD8\xFF", 3) + "COVER OF TRACK " + std::to_string(track));
        images.push_back(pathToUtf8(image));
        rowsBefore.push_back(rowOf(stick, track));
        infrastructure::engine::ArtworkEntry entry;
        entry.trackId = track;
        entry.storage = infrastructure::engine::ArtworkStorage::ImportedPath;
        entry.imageOnStick = pathToUtf8(image);
        entry.libraryCoversInDatabase = false;
        changes.push_back(std::make_shared<RepairArtworkChange>(stick.enginePath(), entry, 5, changes.empty(), nullptr));
    }

    // Every image under covers/ opens and stops after two bytes, as on a
    // damaged stick; the database and everything else read as they are.
    const seabass::testing::ReadStops stops([covers](const fs::path &read) -> std::optional<std::size_t> {
        std::error_code ec;
        if (read.parent_path() == covers || fs::equivalent(read.parent_path(), covers, ec)) {
            return 2;
        }
        return std::nullopt;
    });
    return testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
}

void assertCalm(const QString &note)
{
    assert(!note.contains(QStringLiteral("--")) && !note.contains(QChar(0x2014)) && "no dashes on screen");
    assert(note.contains(QStringLiteral("Fix Cover Art")) && "names the button the user presses");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: artwork_repair_not_read_whole_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);

    // Case 1: 23 images that read short, one counted note naming 20.
    {
        testing::EngineChangeStick stick;
        std::vector<std::string> images;
        std::vector<std::int64_t> rowsBefore;
        const SaveLoopResult saved = repairShort(fixture, "not_read_whole_296_many", 23, images, rowsBefore, stick);
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty());
        for (std::int64_t track = 1; track <= 23; ++track) {
            assert(rowOf(stick, track) == rowsBefore[static_cast<std::size_t>(track - 1)] && "keeps the cover it had");
        }

        QStringList about;
        for (const QString &note : saved.notes) {
            if (note.contains(QStringLiteral("could not be read whole"))) {
                about << note;
            }
        }
        if (about.size() != 1) {
            for (const QString &note : saved.notes) {
                std::cerr << "note: " << note.toStdString() << "\n";
            }
        }
        assert(about.size() == 1 && "one counted note, not one a track");
        const QString note = about.front();
        assert(note.startsWith(QStringLiteral("23 cover images could not be read whole")));
        assert(note.contains(QStringLiteral("the first 20 named here, every one in the log")));
        int named = 0;
        for (const std::string &image : images) {
            named += note.contains(QString::fromStdString(image)) ? 1 : 0;
        }
        assert(named == 20 && "names the first 20, no more");
        assertCalm(note);
        std::cout << "case 1 (23 short images: one counted note naming 20, covers kept) OK\n";
    }

    // Case 2: a single image that reads short.
    {
        testing::EngineChangeStick stick;
        std::vector<std::string> images;
        std::vector<std::int64_t> rowsBefore;
        const SaveLoopResult saved = repairShort(fixture, "not_read_whole_296_one", 1, images, rowsBefore, stick);
        assert(saved.error.isEmpty());
        assert(rowOf(stick, 1) == rowsBefore.front());
        QStringList about;
        for (const QString &note : saved.notes) {
            if (note.contains(QStringLiteral("could not be read whole"))) {
                about << note;
            }
        }
        assert(about.size() == 1);
        assert(about.front().startsWith(QStringLiteral("1 cover image could not be read whole, so its track keeps")));
        assert(about.front().contains(QString::fromStdString(images.front())));
        assertCalm(about.front());
        std::cout << "case 2 (one short image: one note in the singular) OK\n";
    }

    std::cout << "artwork_repair_not_read_whole_test: all cases passed\n";
    return 0;
}
