// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Browse's "Delete from Stick..." reads before it asks
// (planTrackDelete), on a copy of a real stick
// (tests/fixtures/anonymized_library), and each reason it refuses for.

#include "twin_files_fixture.hpp"

#include <QString>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/track_delete_plan.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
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
        return planTrackDelete(stick.pioneerPath(), stick.enginePath(), QString::fromStdString(file));
    }
};

// `unsure`: refused for want of knowing which file is meant, not because
// something went wrong or cannot be done.
void requireRefusal(const TrackDeletePlan &plan, const QString &holds, bool unsure)
{
    const QString said = trackDeleteRefusal(plan, QStringLiteral("A Track"));
    require(said.startsWith(QStringLiteral("\"A Track\" is not deleted")) && said.contains(holds),
            "expected \"" + holds.toStdString() + "\", got: " + said.toStdString());
    require(trackDeleteUnsure(plan) == unsure, said.toStdString() + (unsure ? ": is a decision" : ": is not a decision"));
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
        require(trackDeleteRefusal(plan, QStringLiteral("A Track")).isEmpty() && !trackDeleteUnsure(plan), "nothing to refuse");
    }
    std::cout << "case 1 (a track in all three libraries) OK\n";

    // One no library lists, as a track an import still waits to copy.
    requireRefusal(reader.plan(pathToUtf8(stick.root / "Contents" / "not there.mp3")), QStringLiteral("no library on the stick lists it"), false);
    std::cout << "case 2 (not on the stick yet) OK\n";

    // A streaming row of Engine's.
    {
        const std::string row = engineRow(file, "../");
        require(testing::sqlExec(stick.db, "UPDATE Track SET streamingSource = 'Tidal' WHERE " + row), "made streaming");
        const TrackDeletePlan plan = reader.plan(file);
        require(plan.streaming, "Engine's row is a streaming track");
        requireRefusal(plan, QStringLiteral("streaming track"), false);
        require(testing::sqlExec(stick.db, "UPDATE Track SET streamingSource = NULL WHERE " + row), "made plain again");
    }
    std::cout << "case 3 (a streaming track) OK\n";

    // Two files whose names differ only in how the accent is written: the
    // plan has the chosen one's rows and playlists, and a library that
    // lists the other alone has none. Where the stick does not say whether
    // they are two, neither goes.
    if (const auto twins = testing::makeTwinFiles(stick.root, "chosen")) {
        const std::string composed = pathToUtf8(stick.root / pathFromUtf8(twins->composed));
        const std::string decomposed = pathToUtf8(stick.root / pathFromUtf8(twins->decomposed));
        testing::plantRekordboxRow(stick, twins->decomposed, "Decomposed", "Twin Kept");
        testing::plantOneLibraryRow(stick, twins->decomposed, "Decomposed");
        testing::plantRekordboxRow(stick, twins->composed, "Composed", "Twin Chosen");
        testing::plantEngineRowFor(stick, twins->composed, "Composed", "Twin Chosen");
        const auto requireOnly = [&](const std::string &chosen, const std::string &title, const std::string &listed,
                                     const QStringList &having) {
            const TrackDeletePlan plan = reader.plan(chosen);
            require(trackDeleteRefusal(plan, QString::fromStdString(title)).isEmpty(), title + " can go");
            require(plan.having == having, title + " is in " + plan.having.join(QLatin1Char(' ')).toStdString());
            require(plan.playlists == std::set<std::string>{listed}, title + ": only its own playlist is named");
            require(plan.entry.title == title && plan.entry.rows.size() == 3, title + ": a row or a stand-in of each library");
            for (const domain::Track &row : plan.entry.rows) {
                require(row.filePath == chosen, title + ": no row of the other file: " + row.filePath);
            }
        };
        requireOnly(composed, "Composed", "Twin Chosen", {QStringLiteral("rekordbox"), QStringLiteral("engine")});
        requireOnly(decomposed, "Decomposed", "Twin Kept", {QStringLiteral("rekordbox"), QStringLiteral("onelibrary")});

        const fs::path folder = pathFromUtf8(composed).parent_path().filename();
        infrastructure::paths::setFolderListingRuleForTesting([folder](const fs::path &listed, std::set<std::string> &names) {
            if (listed.filename() == folder) {
                names.clear();
            }
        });
        for (const std::string &chosen : {composed, decomposed}) {
            // Both open, so there is no missing file to settle first.
            requireRefusal(reader.plan(chosen), QStringLiteral("two files on the stick have almost the same name"), true);
        }
        infrastructure::paths::setFolderListingRuleForTesting({});
        std::cout << "case 4 (two files under one path key) OK\n";
    }

    // The same two in one library, with a file missing: the one that is
    // there is not the other's. In two libraries they are one file.
    if (const auto twins = testing::makeTwinFiles(stick.root, "missing")) {
        testing::plantRekordboxRow(stick, twins->composed, "Lost composed", "Lost One");
        testing::plantRekordboxRow(stick, twins->decomposed, "Lost decomposed", "Lost Two");
        for (const std::string &gone : {twins->composed, twins->decomposed}) {
            fs::remove(stick.root / pathFromUtf8(gone));
            for (const std::string &chosen : {twins->composed, twins->decomposed}) {
                const TrackDeletePlan plan = reader.plan(pathToUtf8(stick.root / pathFromUtf8(chosen)));
                requireRefusal(plan, QStringLiteral("\n1. If a file is missing, copy it back to its folder"), true);
            }
        }
        const auto pair = testing::makeTwinFiles(stick.root, "shared");
        testing::plantRekordboxRow(stick, pair->composed, "Shared");
        testing::plantEngineRowFor(stick, pair->decomposed, "Shared");
        fs::remove(stick.root / pathFromUtf8(pair->decomposed));
        for (const std::string &chosen : {pair->composed, pair->decomposed}) {
            const TrackDeletePlan plan = reader.plan(pathToUtf8(stick.root / pathFromUtf8(chosen)));
            require(trackDeleteRefusal(plan, QStringLiteral("Shared")).isEmpty()
                        && plan.having == QStringList({QStringLiteral("rekordbox"), QStringLiteral("engine")}),
                    "one file, spelled another way by each library, can go");
        }
        std::cout << "case 4b (two tracks of one library, a file missing) OK\n";
    }

    // Two files of which the libraries name one, and a row in a third
    // spelling, here capitals: it may mean either, so neither goes.
    if (const auto twins = testing::makeTwinFiles(stick.root, "unlisted")) {
        const std::string third = "Contents/Twins/UNLISTED\xC3\xA9.mp3";
        testing::plantRekordboxRow(stick, twins->composed, "Unlisted composed");
        testing::plantOneLibraryRow(stick, third, "Unlisted third");
        for (const std::string &chosen : {twins->composed, third}) {
            const TrackDeletePlan plan = reader.plan(pathToUtf8(stick.root / pathFromUtf8(chosen)));
            require(plan.fileUnsure, chosen + ": beside a file no library names, it is not known which is meant");
            requireRefusal(plan, plan.twoFiles ? QStringLiteral("two files on the stick") : QStringLiteral("more than one file of this name"),
                           true);
        }
        // As exFAT has it: the third spelling opens as one of the two, and
        // the folder lists only those. No library names a missing file.
        const fs::path opens = stick.root / pathFromUtf8(third);
        const bool made = !fs::exists(opens);
        if (made) {
            std::ofstream(opens) << "one of the two";
        }
        infrastructure::paths::setFolderListingRuleForTesting([hidden = pathToUtf8(opens.filename())](const fs::path &, std::set<std::string> &names) {
            names.erase(hidden);
        });
        const TrackDeletePlan plan = reader.plan(pathToUtf8(stick.root / pathFromUtf8(twins->composed)));
        infrastructure::paths::setFolderListingRuleForTesting({});
        if (made) {
            fs::remove(opens);
        }
        require(plan.fileUnsure && plan.twoFiles, "two files that are there: the plan says so");
        requireRefusal(plan, QStringLiteral("\n1. Rename or remove one of them %1.\n2. Check the stick again")
                                    .arg(QLatin1String(infrastructure::paths::RenameTwinWhere)), true);
        std::cout << "case 5 (a third spelling beside a file no library names) OK\n";
    }

    // A file this Mac cannot open, or cannot tell from another (#477).
    for (const auto trouble : {infrastructure::NameTrouble::Unopenable, infrastructure::NameTrouble::Twins}) {
        const bool closed = trouble == infrastructure::NameTrouble::Unopenable;
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &) { return infrastructure::nameTroubleCode(trouble); };
        const TrackDeletePlan plan = reader.plan(file);
        infrastructure::doubtAboutNameForTesting = nullptr;
        require(plan.fileUnsure && plan.cannotOpen == closed && plan.twoFiles == !closed, "the plan says which");
        requireRefusal(plan, closed ? QStringLiteral("this Mac cannot open it") : QStringLiteral("Rename or remove one of them"), true);
    }
    std::cout << "case 5b (a name a Mac cannot open, or takes for another's) OK\n";

    // Several at once: for each what it comes to by itself, the two files of
    // almost one name and those in doubt too.
    {
        QStringList files{QString::fromStdString(file), pathToQString(stick.root / "Contents" / "not there.mp3")};
        for (const char *stem : {"chosen", "missing", "shared", "unlisted"}) {
            for (const char *accent : {"\xC3\xA9", "e\xCC\x81"}) {
                files << pathToQString(stick.root / pathFromUtf8("Contents/Twins/" + std::string(stem) + accent + ".mp3"));
            }
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
        const std::vector<TrackDeletePlan> plans = planTrackDeletes(stick.pioneerPath(), stick.enginePath(), files);
        require(plans.size() == static_cast<std::size_t>(files.size()), "a plan for each");
        int going = 0;
        for (std::size_t i = 0; i < plans.size(); ++i) {
            const QString &one = files[static_cast<qsizetype>(i)];
            const std::string what = one.toStdString();
            const TrackDeletePlan alone = reader.plan(what);
            const TrackDeletePlan &plan = plans[i];
            const auto paths = [](const TrackDeletePlan &of) {
                std::vector<std::string> all;
                for (const domain::Track &row : of.entry.rows) {
                    all.push_back(row.format + " " + row.filePath);
                }
                return all;
            };
            require(plan.entry.filePath == what, what + ": in the order asked");
            require(plan.having == alone.having && plan.playlists == alone.playlists && plan.bytes == alone.bytes
                        && plan.entry.title == alone.entry.title && plan.entry.standIns == alone.entry.standIns
                        && plan.entry.otherFiles == alone.entry.otherFiles && paths(plan) == paths(alone),
                    what + ": the rows as by itself");
            require(trackDeleteRefusal(plan, one) == trackDeleteRefusal(alone, one)
                        && trackDeleteUnsure(plan) == trackDeleteUnsure(alone),
                    what + ": refused as by itself");
            require(trackDeleteReason(plan).isEmpty() == trackDeleteRefusal(plan, one).isEmpty(),
                    what + ": a short reason where it is refused, and only there");
            going += trackDeleteReason(plan).isEmpty() ? 1 : 0;
        }
        require(going >= 1 && going < static_cast<int>(plans.size()), "some go, some do not: " + std::to_string(going));
    }
    std::cout << "case 5c (several at once) OK\n";

    // A library that cannot be read: named, and nothing goes.
    {
        std::ofstream(pathFromUtf8(stick.db), std::ios::binary | std::ios::trunc) << "this is no database at all";
        const TrackDeletePlan plan = reader.plan(file);
        require(plan.unreadable == QStringList{QStringLiteral("engine")},
                "Engine is unreadable: " + plan.unreadable.join(QLatin1Char(' ')).toStdString());
        requireRefusal(plan, QStringLiteral("Engine DJ on this stick could not be read"), false);
        // Also when the file is in doubt: the library comes first.
        TrackDeletePlan both = plan;
        both.fileUnsure = true;
        requireRefusal(both, QStringLiteral("Engine DJ on this stick could not be read"), false);
    }
    std::cout << "case 6 (a library that cannot be read) OK\n";

    std::cout << "track_delete_plan_test: all cases passed\n";
    return 0;
}
