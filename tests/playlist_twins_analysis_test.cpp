// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Kid in the folder Odd (rekordbox) and one top-level playlist "Odd/Kid"
// (Engine) have one path (#324). Analyse again and Restore original
// analysis take the tracks of the one that was meant, never the other's,
// and nothing at all when it is not known which. The tracks' files are not
// on this stick and what is kept of them cannot be read, so every track
// either run takes is one it names as left alone: no audio is needed.
// And what both say of two files of almost one name (#479).

#include "twin_files_fixture.hpp"

#include "application/path_key.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/analysis_restore_prepare.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/track_reanalysis_prepare.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

#include <QGuiApplication>

#include <djinterop/djinterop.hpp>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failed = 0;

// A fault of the code under test: the rest is still looked at.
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

std::set<std::string> names(const std::vector<LeftOut> &left)
{
    std::set<std::string> out;
    for (const LeftOut &one : left) {
        out.insert(application::normalizedPathKey(one.sourceFile));
    }
    return out;
}

// Two files whose names differ in how an accent is stored (#479). Nothing
// on a disk that takes the two for one.
void twoFilesOfAlmostOneName(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "playlist_twins_files");
    const auto untold = testing::makeTwinFiles(stick.root, "untold");
    if (!untold) {
        return;
    }
    // rekordbox's only row is in capitals and may mean either.
    testing::plantRekordboxRow(stick, "Contents/Twins/UNTOLD\xC3\xA9.mp3", "Third");
    testing::plantOneLibraryRow(stick, untold->composed, "Chosen");
    testing::plantEngineRowFor(stick, untold->composed, "Chosen");
    // Both listed, each by its own name, in one playlist.
    const auto both = testing::makeTwinFiles(stick.root, "both");
    testing::plantEngineRowFor(stick, both->composed, "First", "Both");
    testing::plantEngineRowFor(stick, both->decomposed, "Second", "Both");

    // Listed likewise, and the second's file is gone since: its row is no
    // second row of the first.
    const auto lost = testing::makeTwinFiles(stick.root, "lost");
    testing::plantEngineRowFor(stick, lost->composed, "Third", "Lost");
    testing::plantEngineRowFor(stick, lost->decomposed, "Fourth", "Lost");
    fs::remove(stick.root / pathFromUtf8(lost->decomposed));

    const auto full = [&](const std::string &relative) { return pathToUtf8(stick.root / pathFromUtf8(relative)); };
    const fs::path kept = infrastructure::local::keptRekordboxAnalysisFile(stick.root, application::normalizedPathKey(untold->composed));
    fs::create_directories(kept.parent_path());
    std::ofstream(kept, std::ios::binary) << "not a kept analysis";

    const application::CancellationToken cancel;
    const auto saysWhy = [&](const std::vector<LeftOut> &left, const std::string &what) {
        check(left.size() == 1 && left.front().sourceFile == full(untold->composed)
                  && left.front().why.find("cannot tell which of them rekordbox means") != std::string::npos
                  && left.front().why.find("rename or remove one of them") != std::string::npos
                  && !left.front().why.ends_with("."),
              what + ": left alone, and why: " + (left.empty() ? std::string("nothing said") : left.front().why));
    };
    ReanalysisRequest again;
    again.rekordboxPath = stick.pioneerPath();
    again.enginePath = stick.enginePath();
    again.analyser = [](const std::string &, const application::CancellationToken &, std::string *whyNot) {
        *whyNot = "not analysed here";
        return std::shared_ptr<const ImportAnalysis>();
    };
    again.filePath = full(untold->composed);
    const auto refused = prepareReanalysis(again, cancel);
    saysWhy(refused.leftAlone, "analyse again");
    check(refused.changes.empty(), "analyse again: nothing staged");

    AnalysisRestoreRequest back;
    back.rekordboxPath = stick.pioneerPath();
    back.enginePath = stick.enginePath();
    back.filePath = full(untold->composed);
    const auto notBack = prepareAnalysisRestore(back, cancel);
    saysWhy(notBack.leftAlone, "restore");

    // Engine lists only the other of two tracks that OneLibrary lists both,
    // and that one has lost its file: not the first's row.
    const auto apart = testing::makeTwinFiles(stick.root, "apart");
    testing::plantRekordboxRow(stick, apart->composed, "Chosen");
    testing::plantOneLibraryRow(stick, apart->composed, "Chosen");
    testing::plantOneLibraryRow(stick, apart->decomposed, "Other");
    testing::plantEngineRowFor(stick, apart->decomposed, "Other");
    fs::remove(stick.root / pathFromUtf8(apart->decomposed));
    const fs::path keptApart = infrastructure::local::keptRekordboxAnalysisFile(stick.root, application::normalizedPathKey(apart->composed));
    fs::create_directories(keptApart.parent_path());
    std::ofstream(keptApart, std::ios::binary) << "not a kept analysis";
    again.filePath = back.filePath = full(apart->composed);
    for (const auto &left : {prepareReanalysis(again, cancel).leftAlone, prepareAnalysisRestore(back, cancel).leftAlone}) {
        check(left.size() == 1 && left.front().why.find("cannot tell which of them Engine DJ means") != std::string::npos,
              "only the other's row in Engine, OneLibrary lists both: left alone, and why: "
                  + (left.empty() ? std::string("nothing said") : left.front().why));
    }

    again.filePath.clear();
    again.playlist = "Both";
    again.playlistTitles = {"Both"};
    const auto one = prepareReanalysis(again, cancel);
    check(std::any_of(one.leftAlone.begin(), one.leftAlone.end(),
                      [&](const LeftOut &left) {
                          return left.sourceFile == full(both->decomposed)
                                 && left.why.find("almost the same name") != std::string::npos;
                      }),
          "analyse again, a playlist: the second of the two is named, not passed over");

    again.playlist = "Lost";
    again.playlistTitles = {"Lost"};
    const auto gone = prepareReanalysis(again, cancel);
    check(std::any_of(gone.leftAlone.begin(), gone.leftAlone.end(),
                      [&](const LeftOut &left) {
                          return left.sourceFile == full(lost->decomposed)
                                 && left.why.find("almost the same name") != std::string::npos;
                      }),
          "analyse again, a playlist, the second's file gone: it is named, not taken for the first");
}

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_twins_analysis");

    // One track of rekordbox's goes into its Kid, one of Engine's into its
    // "Odd/Kid".
    const auto firstWithFile = [](const std::vector<domain::Track> &rows) {
        for (const domain::Track &row : rows) {
            if (!row.filePath.empty()) {
                return row;
            }
        }
        require(false, "the fixture has a track with a file");
        return domain::Track{};
    };
    const domain::Track ours =
        firstWithFile(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll());
    const domain::Track theirs =
        firstWithFile(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll());
    const std::string inRekordbox = application::normalizedPathKey(ours.filePath);
    const std::string inEngine = application::normalizedPathKey(theirs.filePath);
    require(inRekordbox != inEngine, "two tracks");
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        const auto odd = rows.createPlaylist(0, "Odd", true);
        const auto kid = rows.createPlaylist(odd, "Kid", false);
        rows.appendPlaylistEntries(kid, {static_cast<std::uint32_t>(std::stoul(ours.sourceId))});
        require(rows.commit(), "rekordbox's Kid in Odd is written");
        auto db = djinterop::engine::load_database(stick.engineUtf8());
        auto twin = db.create_root_playlist("Odd/Kid");
        twin.add_track_back(*db.track_by_id(std::stoll(theirs.sourceId)));
    }
    for (const domain::Track &r : {ours, theirs}) {
        const std::string key = application::normalizedPathKey(pathToUtf8(fs::relative(pathFromUtf8(r.filePath), stick.root)));
        const fs::path kept = infrastructure::local::keptRekordboxAnalysisFile(stick.root, key);
        fs::create_directories(kept.parent_path());
        std::ofstream(kept, std::ios::binary) << "not a kept analysis";
        std::error_code ec;
        fs::remove(pathFromUtf8(r.filePath), ec);
    }

    const application::CancellationToken cancel;
    const auto again = [&](const std::vector<std::string> &titles) {
        ReanalysisRequest request;
        request.rekordboxPath = stick.pioneerPath();
        request.enginePath = stick.enginePath();
        request.playlist = "Odd/Kid";
        request.playlistTitles = titles;
        return prepareReanalysis(request, cancel);
    };
    const auto back = [&](const std::vector<std::string> &titles) {
        AnalysisRestoreRequest request;
        request.rekordboxPath = stick.pioneerPath();
        request.enginePath = stick.enginePath();
        request.playlist = "Odd/Kid";
        request.playlistTitles = titles;
        request.stickId = "twins";
        return request;
    };
    const std::vector<std::string> folded{"Odd", "Kid"};
    const std::vector<std::string> whole{"Odd/Kid"};

    check(names(again(folded).leftAlone) == std::set{inRekordbox}, "analyse again: rekordbox's Kid in Odd alone");
    check(names(again(whole).leftAlone) == std::set{inEngine}, "analyse again: Engine's Odd/Kid alone");
    const auto unsure = again({});
    check(unsure.tracks == 0 && unsure.changes.empty() && unsure.refusal.find("different playlists") != std::string::npos,
            "analyse again: refused when it is not known which");

    check(names(prepareAnalysisRestore(back(folded), cancel).leftAlone) == std::set{inRekordbox},
            "restore: rekordbox's Kid in Odd alone");
    check(names(prepareAnalysisRestore(back(whole), cancel).leftAlone) == std::set{inEngine},
            "restore: Engine's Odd/Kid alone");
    const auto unsureBack = prepareAnalysisRestore(back({}), cancel);
    check(unsureBack.tracks == 0 && unsureBack.refusal.find("different playlists") != std::string::npos,
            "restore: refused when it is not known which");

    twoFilesOfAlmostOneName(pathFromUtf8(argv[1]));

    // The menu's count, asked and warmed: each its own, none without titles.
    const auto cached = [&](const std::vector<std::string> &titles) {
        return keptCountFromCache("twins", keptPlaylistKey("Odd/Kid", titles));
    };
    check(countKeptOriginals(back(folded), cancel) == 1 && countKeptOriginals(back(whole), cancel) == 1
                && countKeptOriginals(back({}), cancel) == -1,
            "the count is the one playlist's");
    forgetKeptAnalysisNames();
    warmKeptCounts(back({}), cancel);
    check(cached(folded) == 1 && cached(whole) == 1 && cached({}) == -1, "the warmed counts are each playlist's own");
    if (failed == 0) {
        std::cout << "analyse again and restore take one of two playlists that read the same (#324) OK\n";
    }
    return failed == 0 ? 0 : 1;
}
