// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Browse's "Delete from Stick..." reads before it asks
// (planTrackDelete), on a copy of a real stick
// (tests/fixtures/anonymized_library), and each reason it refuses for.

#include <QString>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "gui/edit/track_delete_plan.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/local/stick_trouble_history.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "engine_change_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

void require(bool ok, const std::string &why)
{
    if (!ok) {
        std::cerr << "track_delete_plan_test: " << why << "\n";
        std::exit(1);
    }
}

struct Reader
{
    testing::EngineChangeStick stick;

    TrackDeletePlan plan(const std::string &file) const
    {
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
        return planTrackDelete(stick.pioneerPath(), stick.enginePath(), QString::fromStdString(file), pathToQString(stick.root),
                               QStringLiteral("TESTSTICK"));
    }
};

void requireRefusal(const TrackDeletePlan &plan, const QString &holds)
{
    const QString said = trackDeleteRefusal(plan, QStringLiteral("A Track"));
    require(said.startsWith(QStringLiteral("\"A Track\" is not deleted")) && said.contains(holds),
            "expected \"" + holds.toStdString() + "\", got: " + said.toStdString());
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: track_delete_plan_test <anonymized_library dir>\n";
        return 2;
    }
    testing::sandboxSeabassHome(testing::scratchRoot() / "track_delete_plan_home");
    const Reader reader{testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "track_delete_plan")};
    const testing::EngineChangeStick &stick = reader.stick;

    // A track in a playlist of OneLibrary's that all three libraries list.
    // The fixture's Engine rows name their files under the Engine library
    // folder; the row of that name is pointed at the stick's own file.
    const auto engineRow = [&](const std::string &path, const std::string &before) {
        return "path = '" + before + pathToGenericUtf8(pathFromUtf8(path).lexically_relative(stick.root)) + "'";
    };
    std::string file;
    std::string playlist;
    {
        const auto read = readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
        require(read.failed.empty() && read.catalogs.rekordbox && read.catalogs.oneLibrary,
                "the fixture reads");
        const auto in = [](const std::vector<domain::Track> &tracks, const std::string &path) {
            return std::any_of(tracks.begin(), tracks.end(),
                               [&](const domain::Track &t) { return application::samePath(t.filePath, path); });
        };
        for (const domain::Track &t : *read.catalogs.oneLibrary) {
            if (file.empty() && !t.playlists.empty() && t.fileSizeBytes > 0 && in(*read.catalogs.rekordbox, t.filePath)
                && testing::sqlScalar(stick.db, "SELECT count(*) FROM Track WHERE " + engineRow(t.filePath, "")) == 1) {
                file = t.filePath;
                playlist = t.playlists.front().name;
            }
        }
        require(!file.empty(), "the fixture has a track all three name");
        require(testing::sqlExec(stick.db, "UPDATE Track SET path = '../' || path WHERE " + engineRow(file, "")), "pointed at it");
    }

    // In all three: every row, its playlists, its size, nothing refused.
    {
        const TrackDeletePlan plan = reader.plan(file);
        require(plan.having == QStringList({QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}),
                "in all three: " + plan.having.join(QLatin1Char(' ')).toStdString());
        require(plan.entry.standIns.empty() && plan.entry.rows.size() >= 3, "a row of each");
        require(plan.playlists.count(playlist) == 1, "its playlist is named: " + playlist);
        require(plan.bytes > 0, "its size is known");
        require(trackDeleteRefusal(plan, QStringLiteral("A Track")).isEmpty(), "nothing to refuse");
    }
    std::cout << "case 1 (a track in all three libraries) OK\n";

    // One no library lists, as a track an import still waits to copy.
    requireRefusal(reader.plan(pathToUtf8(stick.root / "Contents" / "not there.mp3")), QStringLiteral("no library on the stick lists it"));
    std::cout << "case 2 (not on the stick yet) OK\n";

    // A streaming row of Engine's.
    {
        const std::string row = engineRow(file, "../");
        require(testing::sqlExec(stick.db, "UPDATE Track SET streamingSource = 'Tidal' WHERE " + row), "made streaming");
        const TrackDeletePlan plan = reader.plan(file);
        require(plan.streaming, "Engine's row is a streaming track");
        requireRefusal(plan, QStringLiteral("streaming track"));
        require(testing::sqlExec(stick.db, "UPDATE Track SET streamingSource = NULL WHERE " + row), "made plain again");
    }
    std::cout << "case 3 (a streaming track) OK\n";

    // A stick that gave read errors lately.
    {
        const StickWriteKey key{"test-stick-track-delete", {}};
        setStickWriteKeyLookupForTesting([&](const std::string &) { return std::optional(key); });
        require(!reader.plan(file).readErrors, "nothing noted yet");
        noteStickTrouble(key, domain::StickTroubleNote::Event::ReadError);
        requireRefusal(reader.plan(file), QStringLiteral("reading this stick failed"));
        setStickWriteKeyLookupForTesting({});
    }
    std::cout << "case 4 (a stick with read errors) OK\n";

    // A library that cannot be read: named, and nothing goes.
    {
        std::ofstream(pathFromUtf8(stick.db), std::ios::binary | std::ios::trunc) << "this is no database at all";
        const TrackDeletePlan plan = reader.plan(file);
        require(plan.unreadable == QStringList{QStringLiteral("engine")},
                "Engine is unreadable: " + plan.unreadable.join(QLatin1Char(' ')).toStdString());
        requireRefusal(plan, QStringLiteral("Engine DJ on this stick could not be read"));
    }
    std::cout << "case 5 (a library that cannot be read) OK\n";

    std::cout << "track_delete_plan_test: all cases passed\n";
    return 0;
}
