// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Accents stored another way, put right in OneLibrary and Engine by one save
// (#501): a track that no longer qualifies at the save is left out and named
// while the others are written, export.pdb is not touched, the player's kept
// analysis goes along, and Undo puts all of it back. So does the note beside
// rekordbox's kept original of whose it is (#617), where no other track can
// be meant.
//
//   respell_accents_save_test <tests/fixtures/anonymized_library>

#include <QCoreApplication>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/use_cases/find_accent_respellings.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

using namespace seabass;
namespace fs = std::filesystem;
using Item = gui::RespellAccentsChange::Item;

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

const std::string Composed = "J\xc3\xb3ga";
const std::string Decomposed = "Jo\xcc\x81ga";

struct Libraries
{
    std::vector<domain::Track> oneLibrary;
    std::vector<domain::Track> engine;
};

Libraries librariesOf(const testing::EngineChangeStick &stick)
{
    Libraries read{infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
                   infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll()};
    // A track of a streaming service has no file on the stick.
    for (auto *tracks : {&read.oneLibrary, &read.engine}) {
        std::erase_if(*tracks, [](const domain::Track &track) { return !track.streamingSource.empty(); });
    }
    return read;
}

const domain::Track &rowIn(const std::vector<domain::Track> &rows, const std::string &sourceId)
{
    for (const domain::Track &row : rows) {
        if (row.sourceId == sourceId) {
            return row;
        }
    }
    require(false, "row " + sourceId + " is still there");
    return rows.front();
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write(const fs::path &file, std::size_t bytes)
{
    std::ofstream(file, std::ios::binary) << std::string(bytes, 'a');
}

gui::SaveLoopResult save(const testing::EngineChangeStick &stick, const std::shared_ptr<gui::PendingChange> &change,
                         QStringList *notes = nullptr, const QString &cancelAt = {})
{
    application::CancellationToken token;
    const auto status = [&token, cancelAt](const QString &said) {
        if (!cancelAt.isEmpty() && said == cancelAt) {
            token.cancel();
        }
    };
    gui::SaveContext ctx(token, application::NullProgressReporter::instance(), status, stick.pioneerPath(), stick.enginePath());
    auto result = gui::runSaveLoop({change}, ctx);
    if (notes != nullptr) {
        *notes = ctx.summaryNotes();
    }
    return result;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    require(argc == 2, "usage: respell_accents_save_test <fixture>");
    testing::sandboxSeabassHome(testing::scratchRoot() / "respell_accents_save_home");
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "respell_accents_save");
    const std::string root = pathToUtf8(stick.root);
    const fs::path contents = stick.root / "Contents";
    fs::create_directories(contents);

    // Five tracks of each library whose rows hold the decomposed name, as a
    // Mac's Seabass wrote them, while the stick stores it composed. The two
    // libraries' rows share a file.
    constexpr int Tracks = 5;
    const Libraries original = librariesOf(stick);
    require(original.oneLibrary.size() >= Tracks && original.engine.size() >= Tracks, "the fixture has tracks enough");
    std::vector<fs::path> stored;
    std::vector<fs::path> listed;
    for (int i = 0; i < Tracks; ++i) {
        stored.push_back(contents / pathFromUtf8(Composed + std::to_string(i) + ".mp3"));
        listed.push_back(contents / pathFromUtf8(Decomposed + std::to_string(i) + ".mp3"));
        write(listed.back(), 100 + i);
        for (const domain::Track &row : {original.oneLibrary[i], original.engine[i]}) {
            domain::Track file;
            file.filePath = pathToUtf8(listed.back());
            domain::MovedFileFinding finding;
            finding.expectedPath = row.filePath;
            finding.rows = {row};
            finding.candidates.push_back({file, domain::MovedFileCandidate::Confidence::High, "the same"});
            const auto made = save(stick, std::make_shared<gui::RelinkMovedFileChange>(stick.pioneerPath(),
                                                                                       stick.enginePath(), finding, file));
            require(made.error.isEmpty() && made.skippedIds.isEmpty(), "row made: " + made.error.toStdString());
        }
        fs::rename(listed.back(), stored.back());
    }

    const Libraries before = librariesOf(stick);
    std::vector<domain::Track> rows = before.oneLibrary;
    rows.insert(rows.end(), before.engine.begin(), before.engine.end());
    application::CatalogTracks catalogs;
    catalogs.oneLibrary = before.oneLibrary;
    catalogs.engine = before.engine;
    std::vector<Item> items(Tracks);
    int offered = 0;
    for (const auto &one : application::findAccentRespellings(rows, catalogs, root,
                                                              [](const std::string &) { return std::nullopt; })) {
        for (int i = 0; i < Tracks; ++i) {
            if (application::normalizedPathKey(one.finding.expectedPath)
                == application::normalizedPathKey(pathToUtf8(listed[i]))) {
                require(one.offered() && one.finding.rows.size() == 2, "track " + std::to_string(i) + " offered, in "
                            + std::to_string(one.finding.rows.size()) + " rows: " + one.whyNot);
                // The last one was never confirmed, and no size vouches for it.
                items[i] = {one.finding, i != Tracks - 1};
                ++offered;
            }
        }
    }
    require(offered == Tracks, "all of them are found");

    // The player's original analysis, kept for track 0.
    const std::string key = gui::analysisLedgerKeyOf(pathToUtf8(stored[0]), root);
    infrastructure::local::StickKeptEngineAnalysisStore store(stick.root);
    application::KeptEngineAnalysis kept;
    kept.pathKey = key;
    kept.trackId = std::stoll(original.engine[0].sourceId);
    kept.libraryUuid = "00000000-0000-4000-8000-000000000040";
    const auto enginePathOf = [&](std::int64_t id) {
        for (const auto &[row, path] : infrastructure::engine::engineTrackPaths(stick.engineUtf8())) {
            if (row == id) {
                return path;
            }
        }
        return std::string();
    };
    kept.trackFile = enginePathOf(kept.trackId);
    require(kept.trackFile.find(Decomposed) != std::string::npos, "Engine's row holds the listed spelling");
    store.keep(kept);

    // After the check: track 2 got a file under the row's own name, track 3's
    // file went.
    write(listed[2], 102);
    fs::remove(stored[3]);

    const std::string pdb = bytesOf(stick.pioneer / "rekordbox" / "export.pdb");
    QStringList notes;
    const auto change = std::make_shared<gui::RespellAccentsChange>(stick.pioneerPath(), stick.enginePath(), items);
    const auto result = save(stick, change, &notes);
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "saved: " + result.error.toStdString());
    check(change->unitsWritten() == Tracks && change->unitsSkipped() == 3, "two of five are counted as written");
    const std::string said = notes.join(QStringLiteral(" ")).toStdString();
    check(said.find("3 tracks") != std::string::npos && said.find("were left alone") != std::string::npos,
          "the left-out ones are told: " + said);

    const Libraries after = librariesOf(stick);
    for (int i = 0; i < Tracks; ++i) {
        const std::string wanted = pathToUtf8(i < 2 ? stored[i] : listed[i]);
        const domain::Track &one = rowIn(after.oneLibrary, original.oneLibrary[i].sourceId);
        const domain::Track &engine = rowIn(after.engine, original.engine[i].sourceId);
        check(one.filePath == wanted, "OneLibrary, track " + std::to_string(i) + ": " + one.filePath);
        check(engine.filePath == wanted, "Engine, track " + std::to_string(i) + ": " + engine.filePath);
    }
    check(bytesOf(stick.pioneer / "rekordbox" / "export.pdb") == pdb, "export.pdb is not touched");
    const auto now = store.find(key);
    check(now.status == application::KeptEngineAnalysisLookup::Status::Found
              && now.entry.trackFile == enginePathOf(kept.trackId) && now.entry.trackFile != kept.trackFile,
          "the player's kept analysis has the row's new spelling");

    const auto undone = save(stick, std::make_shared<gui::RestoreBackupsChange>(result.backups));
    check(undone.error.isEmpty(), "undone: " + undone.error.toStdString());
    const Libraries back = librariesOf(stick);
    for (int i = 0; i < Tracks; ++i) {
        check(rowIn(back.oneLibrary, original.oneLibrary[i].sourceId).filePath == pathToUtf8(listed[i])
                  && rowIn(back.engine, original.engine[i].sourceId).filePath == pathToUtf8(listed[i]),
              "Undo puts track " + std::to_string(i) + " back");
    }
    check(store.find(key).entry == kept, "Undo puts the kept analysis back");

    // What each library has for track i: both spellings as they were, or both
    // put right.
    const auto bothHave = [&](int i, const fs::path &file) {
        const Libraries read = librariesOf(stick);
        return rowIn(read.oneLibrary, original.oneLibrary[i].sourceId).filePath == pathToUtf8(file)
            && rowIn(read.engine, original.engine[i].sourceId).filePath == pathToUtf8(file);
    };
    const auto changeOf = [&](std::vector<Item> of) {
        return std::make_shared<gui::RespellAccentsChange>(stick.pioneerPath(), stick.enginePath(), std::move(of));
    };
    const auto undo = [&](const gui::SaveLoopResult &of, const std::string &what) {
        const auto taken = save(stick, std::make_shared<gui::RestoreBackupsChange>(of.backups));
        check(taken.error.isEmpty() && bothHave(0, listed[0]) && bothHave(1, listed[1]) && store.find(key).entry == kept,
              what + ": Undo puts all of it back " + taken.error.toStdString());
    };

    // Cancel while the first of two is written: that one stays written, whole.
    {
        const auto two = changeOf({items[0], items[1]});
        const auto stopped = save(stick, two, &notes, QStringLiteral("Putting names right: 1 of 2"));
        const std::string told = notes.join(QStringLiteral(" ")).toStdString();
        check(stopped.error.isEmpty() && two->unitsSkipped() == 1, "stopped: one is counted as not done");
        check(told.find("Stopped at your request: 1 name was put right, 1 not.") != std::string::npos, "and told: " + told);
        check(bothHave(0, stored[0]) && bothHave(1, listed[1]), "the first is right in both libraries, the second as it was");
        undo(stopped, "stopped");
    }
    // With nothing written by then it stays staged.
    {
        const auto stopped = save(stick, changeOf({items[3], items[0]}), &notes, QStringLiteral("Putting names right: 1 of 2"));
        check(stopped.cancelled && stopped.error.isEmpty() && stopped.appliedIds.isEmpty(), "stopped before a write: still staged");
        check(bothHave(0, listed[0]), "and nothing is written");
    }
    // Engine fails at the second track, after OneLibrary took it: the save
    // puts everything back.
    {
        require(testing::sqlExec(stick.db, "CREATE TRIGGER no_more BEFORE UPDATE ON Track WHEN NEW.id = "
                                     + original.engine[1].sourceId + " BEGIN SELECT RAISE(ABORT, 'no more'); END"),
                "a row that can't be written");
        const auto broken = save(stick, changeOf({items[0], items[1]}));
        check(!broken.error.isEmpty() && broken.appliedIds.isEmpty(), "Engine fails: " + broken.error.toStdString());
        check(bothHave(0, listed[0]) && bothHave(1, listed[1]), "and neither library keeps a part of it");
        check(store.find(key).entry == kept, "nor the kept analysis");
        require(testing::sqlExec(stick.db, "DROP TRIGGER no_more"), "the row can be written again");
    }
    // A kept analysis that can't follow is named, and never at the cost of
    // the row.
    const fs::path keptFile = infrastructure::local::keptEngineAnalysisFile(stick.root, key);
    const std::string title = items[0].finding.title();
    {
        infrastructure::fileIsOpenForTesting() = [&](const std::string &file) { return file == pathToUtf8(keptFile); };
        const auto left = save(stick, changeOf({items[0]}), &notes);
        infrastructure::fileIsOpenForTesting() = nullptr;
        const std::string told = notes.join(QStringLiteral(" ")).toStdString();
        check(left.error.isEmpty() && bothHave(0, stored[0]) && store.find(key).entry == kept,
              "a kept analysis that can't be written: the name is right all the same");
        check(told.find("\"" + title + "\"") != std::string::npos
                  && told.find("Undo Last Save brings both back") != std::string::npos, "and it is told: " + told);
        undo(left, "kept analysis left behind");
    }
    {
        const std::string whole = bytesOf(keptFile);
        std::ofstream(keptFile, std::ios::binary) << "damaged";
        const auto left = save(stick, changeOf({items[0]}), &notes);
        const std::string told = notes.join(QStringLiteral(" ")).toStdString();
        check(left.error.isEmpty() && bothHave(0, stored[0]) && bytesOf(keptFile) == "damaged",
              "a damaged one: the name is right, the file is left as it is");
        check(told.find("\"" + title + "\", is damaged") != std::string::npos, "and it is told: " + told);
        std::ofstream(keptFile, std::ios::binary) << whole;
        undo(left, "damaged kept analysis");
    }

    // rekordbox's original, kept for the row's name as it was (#617).
    {
        using Status = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
        const auto placeOf = [&](const fs::path &file) { return "/" + pathToGenericUtf8(file.lexically_relative(stick.root)); };
        const std::string dat = rowIn(librariesOf(stick).oneLibrary, original.oneLibrary[0].sourceId).analysisFile;
        require(dat.size() > 1, "the row names an analysis file");
        infrastructure::local::StickKeptRekordboxAnalysisStore originals(stick.root);
        infrastructure::local::KeptRekordboxAnalysis own;
        own.pathKey = key;
        own.stickPath = placeOf(listed[0]);
        own.audioFileSize = 100;
        own.originalGrid = std::string(64, 'a');
        own.files.push_back({dat, bytesOf(stick.root / pathFromUtf8(dat.substr(1))), std::nullopt, std::nullopt});
        infrastructure::local::KeptRekordboxRecord record;
        record.pathKey = key;
        record.seabassGrids = {std::string(64, 'b')};
        infrastructure::local::KeptRekordboxAnalysis renamed = own;
        renamed.stickPath = placeOf(stored[0]);
        const auto keptNow = [&] {
            const auto found = originals.find(key);
            const auto beside = originals.findRecord(key);
            require(found.status == Status::Found && beside.record == record, "rekordbox's original is kept, its record as it was");
            return found.entry;
        };
        // The repair with `note` kept: what is kept after it, and after Undo.
        const auto repaired = [&](const infrastructure::local::KeptRekordboxAnalysis &note, bool follows, const std::string &what) {
            originals.keep(note, record);
            const auto result = save(stick, changeOf({items[0]}), &notes);
            check(result.error.isEmpty() && bothHave(0, stored[0]), what + ": the name is right " + result.error.toStdString());
            infrastructure::local::KeptRekordboxAnalysis now = keptNow();
            check(now == (follows ? renamed : note), what + (follows ? ": the original is noted for the new name"
                                                                     : ": the original keeps its note"));
            if (follows) {
                const std::string moved =
                    rowIn(librariesOf(stick).oneLibrary, original.oneLibrary[0].sourceId).analysisFile;
                check(moved != dat && gui::keptFollowsItsTrack(now, {moved}, placeOf(stored[0]), root)
                          && now.files[0].datPath == moved,
                      what + ": and found where the repair put the analysis, " + moved);
            }
            undo(result, what);
            check(keptNow() == note, what + ": Undo puts the note back");
            return notes.join(QStringLiteral(" ")).toStdString();
        };
        repaired(own, true, "kept for the old name");

        const std::string almost = placeOf(contents / pathFromUtf8("JO\xcc\x81ga0.mp3"));
        auto other = own;
        other.stickPath = almost;
        repaired(other, false, "kept of a file of almost this name");
        other = own;
        other.audioFileSize = 101;
        repaired(other, false, "kept of a file of another size");

        const fs::path keptOriginal = infrastructure::local::keptRekordboxAnalysisFile(stick.root, key);
        originals.keep(own, record);
        infrastructure::fileIsOpenForTesting() = [&](const std::string &file) { return file == pathToUtf8(keptOriginal); };
        const auto left = save(stick, changeOf({items[0]}), &notes);
        infrastructure::fileIsOpenForTesting() = nullptr;
        const std::string told = notes.join(QStringLiteral(" ")).toStdString();
        check(left.error.isEmpty() && bothHave(0, stored[0]) && keptNow() == own,
              "an original whose note can't be written: the name is right all the same");
        undo(left, "original left behind");
        check(told.find("rekordbox's original analysis, kept for \"" + title + "\", ") != std::string::npos
                  && told.find("Undo Last Save") != std::string::npos, "and it is told: " + told);

        // export.pdb has a row of the key: as the note was, or another
        // song's of almost this name.
        const std::string whole = bytesOf(stick.pioneer / "rekordbox" / "export.pdb");
        const auto putPdb = [&](const std::string &bytes) {
            std::ofstream(stick.pioneer / "rekordbox" / "export.pdb", std::ios::binary) << bytes;
        };
        struct PdbRow
        {
            std::string path;
            std::string analysis;
            bool follows;
            bool told;  // that the original can't be restored now
        };
        const std::vector<PdbRow> spelledSo{{placeOf(listed[0]), {}, false, false}, {placeOf(listed[0]), dat, false, true},
                                            {almost, {}, false, false}, {placeOf(stored[0]), {}, true, false}};
        for (const auto &[path, analysis, follows, isTold] : spelledSo) {
            infrastructure::rekordbox::PdbRowWriter pdbRows(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            infrastructure::rekordbox::PdbRowWriter::NewTrack track;
            track.pathOnStick = path;
            track.title = "almost the same";
            track.date = "2026-12-29";
            track.analyzePath = analysis;
            pdbRows.addTrack(track);
            require(pdbRows.commit(), "export.pdb takes a row");
            const std::string what = "with export.pdb's row for " + path + (analysis.empty() ? "" : ", naming the old analysis");
            const std::string says = repaired(own, follows, what);
            check((says.find("\"" + title + "\", can't be restored as things are now") != std::string::npos) == isTold,
                  what + (isTold ? ": and it is told: " : ": nothing to tell: ") + says);
            putPdb(whole);
        }
        putPdb("not a library");
        const std::string unread = repaired(own, false, "with an export.pdb that can't be read");
        check(unread.find("rekordbox's original analysis, kept for \"" + title + "\", ") != std::string::npos,
              "and it is told: " + unread);
        putPdb(whole);
        originals.drop(key);
    }

    // Nothing left of it at the save: nothing is written, and it stays to do.
    fs::remove(stored[0]);
    const auto none = save(stick, std::make_shared<gui::RespellAccentsChange>(stick.pioneerPath(), stick.enginePath(),
                                                                              std::vector<Item>{items[0]}));
    check(none.error.isEmpty() && none.leftAloneIds.size() == 1, "with none left, the change is left alone");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
