// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A file is what duplicates; a catalog row is one catalog's record of
// one. Everything here is a case where confusing the two would have made
// a real stick's cleanup wrong.
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/track_scope.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass;
using seabass::application::collapseCatalogRows;
using seabass::domain::Track;

namespace
{

Track row(std::string format, std::string sourceId, std::string path, std::string title, double duration,
           int bitrate)
{
    Track t;
    t.format = std::move(format);
    t.sourceId = std::move(sourceId);
    t.filePath = std::move(path);
    t.filename = "song.mp3";
    t.title = std::move(title);
    t.artist = "Kollektiv Turmstrasse";
    t.durationSeconds = duration;
    t.bitrate = bitrate;
    t.fileSizeBytes = 8'000'000;
    return t;
}

bool listsRow(const Track &file, const std::string &format, const std::string &sourceId)
{
    for (const auto &r : file.catalogRows) {
        if (r.format == format && r.sourceId == sourceId) {
            return true;
        }
    }
    return false;
}

}  // namespace

int main()
{
    // The shape of a real stick: three catalogs, one file. It must come
    // out as one copy that knows all three of its rows -- not as three
    // copies, which is what makes a file look like a duplicate of
    // itself.
    {
        std::vector<Track> rows = {
            row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256),
            row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0),
            row("onelibrary", "33", "/stick/Contents/a.mp3", "Sorry", 200.0, 256),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 1);
        assert(files[0].catalogRows.size() == 3);
        assert(listsRow(files[0], "rekordbox", "11"));
        assert(listsRow(files[0], "engine", "22"));
        assert(listsRow(files[0], "onelibrary", "33"));
        std::cout << "case 1 (three catalogs listing one file collapse to one copy) OK\n";
    }

    // Engine stores no bitrate at all. Uncollapsed, a file catalogued
    // there scores 0 kbps and loses to anything -- which on a real stick
    // meant the survivor rule firing on all 435 groups from the Engine
    // side. Collapsed, the file knows the bitrate rekordbox recorded.
    {
        std::vector<Track> rows = {
            row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0),
            row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 1);
        assert(files[0].bitrate == 256);
        // The base row stays the first one given: stable output for a
        // caller that passes its catalogs in a fixed order.
        assert(files[0].format == "engine" && files[0].sourceId == "22");
        std::cout << "case 2 (a gap is filled from another catalog's row for the same file) OK\n";
    }

    // Two genuinely different files of the same recording stay two
    // copies -- this is exactly what cleanup is for, and collapsing them
    // would hide the duplicate instead of finding it.
    {
        std::vector<Track> rows = {
            row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256),
            row("rekordbox", "12", "/stick/Contents/a-1.mp3", "Sorry", 200.0, 320),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 2);
        std::cout << "case 3 (two different files of one recording stay two copies) OK\n";
    }

    // Case and separator spellings of one path name one file: exFAT and
    // NTFS are case-insensitive, and a stick written on Windows is read
    // on Linux.
    {
        std::vector<Track> rows = {
            row("rekordbox", "11", "/stick/Contents/A/Song.mp3", "Sorry", 200.0, 256),
            row("engine", "22", "\\stick\\contents\\a\\song.mp3", "Sorry", 200.0, 0),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 1 && files[0].catalogRows.size() == 2);
        std::cout << "case 4 (case and backslash spellings are the same file) OK\n";
    }

    // A row with no resolvable path cannot be shown to be the same file
    // as anything, so it stands alone. Folding them together on a blank
    // key would merge unrelated files -- the one error here that deletes
    // music.
    {
        std::vector<Track> rows = {
            row("engine", "22", "", "Sorry", 200.0, 0),
            row("engine", "23", "", "Sorry", 200.0, 0),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 2);
        assert(files[0].catalogRows.empty() && files[1].catalogRows.empty());
        std::cout << "case 5 (rows with no path are never folded together) OK\n";
    }

    // A streaming row's path names a cache on another machine, so it is
    // never evidence that two rows are one file.
    {
        Track streaming = row("engine", "22", "/home/dj/tidal-cache/x.flac", "Sorry", 200.0, 0);
        streaming.streamingSource = "TIDAL";
        Track other = row("engine", "23", "/home/dj/tidal-cache/x.flac", "Sorry", 200.0, 0);
        other.streamingSource = "TIDAL";
        auto files = collapseCatalogRows({streaming, other});
        assert(files.size() == 2);
        std::cout << "case 6 (streaming rows are never folded together) OK\n";
    }

    // Cues are the union: a cue that only one catalog knows about is
    // still a cue on that file, and cleanup must not decide otherwise.
    {
        Track rb = row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        rb.cues = {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}};
        Track en = row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        en.cues = {domain::CuePoint{domain::CuePoint::Kind::Hot, 2, 40000.0, "#00FF00", "outro"}};
        auto files = collapseCatalogRows({rb, en});
        assert(files.size() == 1);
        assert(files[0].cues.size() == 2);
        std::cout << "case 7 (cues are the union across a file's rows) OK\n";
    }

    // The whole point, end to end: three catalogs, two real files of one
    // recording. Uncollapsed this is a group of six "copies" whose
    // removal list holds rows for the survivor's own file. Collapsed it
    // is what it actually is -- two copies, one to keep, one to remove,
    // and the removal carries the rows of all three catalogs.
    {
        std::vector<Track> rows = {
            row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 320),
            row("engine", "21", "/stick/Contents/a.mp3", "Sorry", 200.0, 0),
            row("onelibrary", "31", "/stick/Contents/a.mp3", "Sorry", 200.0, 320),
            row("rekordbox", "12", "/stick/Contents/a-1.mp3", "Sorry", 200.0, 128),
            row("engine", "22", "/stick/Contents/a-1.mp3", "Sorry", 200.0, 0),
            row("onelibrary", "32", "/stick/Contents/a-1.mp3", "Sorry", 200.0, 128),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 2);

        auto groups = domain::DuplicateTrackFinder::find(files);
        assert(groups.size() == 1);
        auto plan = domain::DuplicateCleanupPlanner::plan(groups[0]);
        assert(plan.survivor.filePath == "/stick/Contents/a.mp3");
        assert(plan.toRemove.size() == 1);
        assert(plan.toRemove[0].filePath == "/stick/Contents/a-1.mp3");
        // Not one row for the file being kept is in the removal list.
        for (const auto &r : plan.toRemove[0].catalogRows) {
            assert(!listsRow(plan.survivor, r.format, r.sourceId));
        }
        assert(plan.toRemove[0].catalogRows.size() == 3);
        std::cout << "case 8 (six rows, two files: one group, one removal, three rows to drop) OK\n";
    }

    // Playlist membership is the union across formats. A cleanup scoped
    // to a playlist has to see a file whose membership was only recorded
    // in the format it is not reading -- otherwise scoping silently
    // changes which files are candidates, and the formats are meant to
    // carry the same playlists anyway.
    {
        Track rb = row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        rb.playlists = {{"Techno/Peak Time", 3}};
        Track en = row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        en.playlists = {{"Techno/Peak Time", 9}, {"Warmup", 1}};
        auto files = collapseCatalogRows({rb, en});
        assert(files.size() == 1);
        assert(files[0].playlists.size() == 2);
        // First position wins, like every other field here.
        assert(files[0].playlists[0].name == "Techno/Peak Time" && files[0].playlists[0].position == 3);
        assert(domain::TrackScope::playlist("Warmup").matches(files[0]));
        std::cout << "case 9 (playlists are the union across a file's formats) OK\n";
    }

    // A selection names a file, not a row. Picking the track by its
    // Engine row must still select the file when the collapse happened
    // to make rekordbox's row the base.
    {
        std::vector<Track> rows = {
            row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256),
            row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0),
        };
        auto files = collapseCatalogRows(rows);
        assert(files.size() == 1 && files[0].format == "rekordbox");
        auto byEngineRow = domain::TrackScope::arbitrary({{"engine", "22"}});
        assert(byEngineRow.matches(files[0]));
        auto byRekordboxRow = domain::TrackScope::arbitrary({{"rekordbox", "11"}});
        assert(byRekordboxRow.matches(files[0]));
        auto bySomethingElse = domain::TrackScope::arbitrary({{"engine", "99"}});
        assert(!bySomethingElse.matches(files[0]));
        std::cout << "case 10 (a selection by any format's row selects the file) OK\n";
    }

    // Collapse then scope, never the other way round: scoping rows first
    // hands the collapse a partial set, and the file comes out missing
    // the rows that would have had to go with it.
    {
        Track rb = row("rekordbox", "11", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        rb.playlists = {{"Techno", 1}};
        Track en = row("engine", "22", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        // Engine never recorded this file's membership -- the formats
        // have diverged, which is exactly when order starts to matter.
        auto scope = domain::TrackScope::playlist("Techno");

        auto collapsedThenScoped = domain::filterByScope(collapseCatalogRows({rb, en}), scope);
        assert(collapsedThenScoped.size() == 1);
        assert(collapsedThenScoped[0].catalogRows.size() == 2);  // both rows still go with it

        auto scopedThenCollapsed = collapseCatalogRows(domain::filterByScope({rb, en}, scope));
        assert(scopedThenCollapsed.size() == 1);
        assert(scopedThenCollapsed[0].catalogRows.size() == 1);  // Engine's row silently lost
        std::cout << "case 11 (collapse then scope keeps every row that must go with the file) OK\n";
    }

    // An album one catalog recorded and another did not. Same rule as
    // every other gap-fill: the formats describe one library, so a value
    // missing from one of them is one another already holds about that
    // same track.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track en = row("engine", "en1", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        en.album = "Sounds From The Deep";
        en.albumArtist = "Somebody";
        auto files = collapseCatalogRows({rb, en});
        assert(files.size() == 1);
        assert(files[0].album == "Sounds From The Deep");
        assert(files[0].albumArtist == "Somebody");
        std::cout << "case 16 (an album only one catalog recorded survives the collapse) OK\n";
    }

    // --- collapseForCleanupScan: the scan's collapse-or-not decision ---

    // Every catalog readable: rows from all of them fold into files, so a
    // plan can carry each catalog's row and one save can remove them all.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track en = row("engine", "en1", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        application::CatalogTracks catalogs;
        catalogs.rekordbox = std::vector<Track>{rb};
        catalogs.engine = std::vector<Track>{en};

        auto scan = application::collapseForCleanupScan(catalogs, {}, {rb});
        assert(scan.collapsedAcrossCatalogs);
        assert(scan.rows.size() == 1);
        assert(scan.rows[0].catalogRows.size() == 2);
        std::cout << "case 12 (all catalogs readable: rows fold into files) OK\n";
    }

    // A catalog that could not be read: NOT collapsed. A file whose Engine
    // row was never seen would look Engine-free, the save would remove
    // only the rekordbox row, and Engine would be left listing a file
    // rekordbox no longer does -- deduplication manufacturing the split
    // state it exists to prevent. Finding less is the safe failure.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track en = row("engine", "en1", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        application::CatalogTracks catalogs;
        catalogs.rekordbox = std::vector<Track>{rb};
        catalogs.engine = std::vector<Track>{en};

        auto scan = application::collapseForCleanupScan(catalogs, {"onelibrary"}, {rb});
        assert(!scan.collapsedAcrossCatalogs);
        assert(scan.rows.size() == 1);
        // The caller's own row, uncollapsed: no catalogRows, so nothing
        // downstream believes this file has an Engine row to remove.
        assert(scan.rows[0].catalogRows.empty());
        assert(scan.rows[0].sourceId == "rb1");
        std::cout << "case 13 (an unreadable catalog forbids collapsing) OK\n";
    }

    // Streaming rows never reach grouping, from either branch: their path
    // names a cache on another machine, so they must never be a survivor
    // or a doomed copy.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track stream = row("engine", "en2", "/cache/elsewhere.mp3", "Streamed", 200.0, 0);
        stream.streamingSource = "tidal";
        application::CatalogTracks catalogs;
        catalogs.rekordbox = std::vector<Track>{rb};
        catalogs.engine = std::vector<Track>{stream};

        auto collapsed = application::collapseForCleanupScan(catalogs, {}, {rb});
        assert(collapsed.collapsedAcrossCatalogs);
        assert(collapsed.rows.size() == 1);
        assert(collapsed.rows[0].streamingSource.empty());

        auto fallback = application::collapseForCleanupScan(catalogs, {"engine"}, {rb, stream});
        assert(!fallback.collapsedAcrossCatalogs);
        assert(fallback.rows.size() == 1);
        assert(fallback.rows[0].streamingSource.empty());
        std::cout << "case 14 (streaming rows are dropped on both branches) OK\n";
    }

    // OneLibrary's rating and comment (#105) stay out of Clean Up on the
    // fallback paths as on the collapsed one: an unreadable catalog, and
    // nothing supplied at all, hand back the browsed OneLibrary rows
    // without them.
    {
        Track ol = row("onelibrary", "ol1", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        ol.rating = 4;
        ol.comment = "peak time";
        application::CatalogTracks catalogs;
        catalogs.oneLibrary = std::vector<Track>{ol};

        auto unreadable = application::collapseForCleanupScan(catalogs, {"rekordbox"}, {ol});
        assert(!unreadable.collapsedAcrossCatalogs);
        assert(unreadable.rows.size() == 1);
        assert(!unreadable.rows[0].rating.has_value());
        assert(unreadable.rows[0].comment.empty());

        auto nothing = application::collapseForCleanupScan(application::CatalogTracks{}, {}, {ol});
        assert(!nothing.collapsedAcrossCatalogs);
        assert(!nothing.rows[0].rating.has_value());
        assert(nothing.rows[0].comment.empty());
        std::cout << "case 18 (the fallbacks leave OneLibrary's rating and comment out too) OK\n";
    }

    // Nothing supplied at all falls back rather than reporting a
    // cross-catalog scan that saw nothing -- which would read as "no
    // duplicates on this stick" instead of "this scan was handed nothing".
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        application::CatalogTracks empty;
        auto scan = application::collapseForCleanupScan(empty, {}, {rb});
        assert(!scan.collapsedAcrossCatalogs);
        assert(scan.rows.size() == 1);
        std::cout << "case 15 (no catalog supplied anything: falls back, does not claim a collapse) OK\n";
    }

    // #263: cues one catalog could not read are the file's, whichever
    // catalog that is.
    for (const bool first : {true, false}) {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/b.mp3", "Sorry", 200.0, 256);
        Track en = row("engine", "en1", "/stick/Contents/b.mp3", "Sorry", 200.0, 256);
        (first ? rb : en).cuesDamaged = true;
        (first ? rb : en).cueFileMissing = true;
        const auto files = collapseCatalogRows({rb, en});
        assert(files.size() == 1 && files[0].cuesDamaged && files[0].cueFileMissing);
        assert(files[0].catalogRows[0].cuesDamaged == first && files[0].catalogRows[1].cuesDamaged != first);
    }
    std::cout << "case 19 (unread cues in either catalog mark the file) OK\n";

    // #424: the fold leaves OneLibrary's rating and comment out of the file
    // (case 17), but its row ref keeps them, so the save's look at the stick
    // compares OneLibrary's row with what OneLibrary held, not with nothing.
    // Without them every rated or commented copy read as changed at Save and
    // its group was never cleaned.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        Track ol = row("onelibrary", "ol1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        ol.rating = 4;
        ol.comment = "peak time";
        application::CatalogTracks catalogs;
        catalogs.rekordbox = std::vector<Track>{rb};
        catalogs.oneLibrary = std::vector<Track>{ol};
        const auto scan = application::collapseForCleanupScan(catalogs, {}, {});
        assert(scan.collapsedAcrossCatalogs && scan.rows.size() == 1);
        const Track &file = scan.rows[0];
        assert(!file.rating.has_value() && file.comment.empty());
        bool sawOne = false;
        for (const auto &ref : file.catalogRows) {
            if (ref.format == "onelibrary") {
                sawOne = true;
                assert(ref.annotation.rating == std::optional<int>(4));
                assert(ref.annotation.comment == "peak time");
            } else {
                assert(!ref.annotation.rating.has_value() && ref.annotation.comment.empty());
            }
        }
        assert(sawOne);
        std::cout << "case 21 (OneLibrary's row ref keeps its rating and comment after the fold) OK\n";
    }

    std::cout << "all collapse_catalog_rows_test cases passed\n";
    // #105: OneLibrary's reader reads ratings and comments now. Clean Up
    // must not release a group it held because of that: here the
    // survivor's file is rated only in OneLibrary, the doomed copy in
    // export.pdb. Removing the doomed rows takes export.pdb's rating 3 with
    // them while the survivor's export.pdb row has none, so the group is
    // held, as it was before OneLibrary's value was read. And a doomed
    // copy rated only in OneLibrary is held no less than before.
    {
        Track survivorRb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        Track survivorOne = row("onelibrary", "ol1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        survivorOne.rating = 3;
        survivorOne.comment = "only in OneLibrary";
        Track doomedRb = row("rekordbox", "rb2", "/stick/Contents/b.mp3", "Sorry", 200.0, 128);
        doomedRb.rating = 3;
        doomedRb.comment = "only in OneLibrary";
        Track doomedOne = row("onelibrary", "ol2", "/stick/Contents/b.mp3", "Sorry", 200.0, 128);
        application::CatalogTracks catalogs;
        catalogs.rekordbox = std::vector<Track>{survivorRb, doomedRb};
        catalogs.oneLibrary = std::vector<Track>{survivorOne, doomedOne};
        const auto scan = application::collapseForCleanupScan(catalogs, {}, {});
        assert(scan.collapsedAcrossCatalogs && scan.rows.size() == 2);
        domain::DuplicateGroup group;
        group.tracks = scan.rows;
        const auto plan = domain::DuplicateCleanupPlanner::plan(group);
        assert(plan.survivor.filePath == "/stick/Contents/a.mp3");
        assert(plan.hasUnpreservableDataAtRisk && "held: export.pdb's rating would go with the doomed rows");
        std::cout << "case 17 (a rating only OneLibrary holds for the survivor does not release a group) OK\n";
    }

    // Kid in the folder Odd and a top-level "Odd/Kid" read the same (#324):
    // a file in one in rekordbox and in the other in Engine is in both. The
    // same playlist in two libraries stays one, its titles known from either.
    {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        Track en = row("engine", "e1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        rb.playlists = {{"Odd/Kid", 0, 0, {"Odd", "Kid"}}, {"Same", 0, 0, {}}};
        en.playlists = {{"Odd/Kid", 0, 0, {"Odd/Kid"}}, {"Same", 0, 0, {"Same"}}};
        const auto files = application::collapseCatalogRows({rb, en});
        assert(files.size() == 1 && files[0].playlists.size() == 3);
        assert(files[0].playlists[1].titles == std::vector<std::string>{"Same"});
        assert((files[0].playlists[2].titles == std::vector<std::string>{"Odd/Kid"}));
        std::cout << "case 18 (two playlists that read the same stay two) OK\n";
    }

    // #377: a folded track keeps a .DAT list only of the analysis file it
    // names (the first row's). A OneLibrary row naming another file brings
    // none; one naming the same file, spelled otherwise, fills the gap.
    for (const bool sameFile : {false, true}) {
        Track rb = row("rekordbox", "rb1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        Track one = row("onelibrary", "ol1", "/stick/Contents/a.mp3", "Sorry", 200.0, 320);
        rb.analysisFile = "/PIONEER/USBANLZ/P016/0000875E/ANLZ0000.DAT";
        one.analysisFile = sameFile ? "/PIONEER/USBANLZ/p016/0000875e/ANLZ0000.DAT"
                                    : "/PIONEER/USBANLZ/P02B/00011D3A/ANLZ0000.DAT";
        one.datCues = std::vector<domain::CuePoint>{};
        one.datCuesFile = one.analysisFile;
        const auto files = application::collapseCatalogRows({rb, one});
        assert(files.size() == 1 && files[0].analysisFile == rb.analysisFile);
        assert(files[0].datCues.has_value() == sameFile);
        assert(files[0].datCuesFile == (sameFile ? one.analysisFile : std::string()));
    }
    std::cout << "case 20 (a .DAT list only of the file the folded track names) OK\n";

    // Two files under one path key, which a case-sensitive or exFAT stick
    // can hold, stay two (#432).
    {
        const auto folder = testing::scratchRoot() / "seabass_collapse_spellings";
        std::filesystem::remove_all(folder);
        std::filesystem::create_directories(folder);
        const auto plant = [&folder](const char *name) { std::ofstream(folder / name) << 'a'; };
        const std::string lower = pathToUtf8(folder / "a.mp3");
        const std::string upper = pathToUtf8(folder / "A.mp3");
        const std::string mixed = pathToUtf8(folder / "a.MP3");
        plant("a.mp3");
        const bool ignoresCase = std::filesystem::exists(pathFromUtf8(upper));

        // One file, one spelling of which may open nothing.
        auto files = collapseCatalogRows({row("rekordbox", "11", lower, "Sorry", 200.0, 256),
                                          row("onelibrary", "33", upper, "Sorry", 200.0, 256)});
        assert(files.size() == 1 && files[0].catalogRows.size() == 2 && !files[0].spellingUnsure);
        std::cout << "one file spelled two ways stays one OK\n";

        if (ignoresCase) {
            std::cout << "SKIPPED on a disk that ignores letter case: two files under one key\n";
        } else {
            plant("A.mp3");
            const std::vector<Track> rows = {row("rekordbox", "11", lower, "Sorry", 200.0, 256),
                                             row("onelibrary", "33", upper, "Sorry", 200.0, 256),
                                             row("engine", "22", lower, "Sorry", 200.0, 0)};
            files = collapseCatalogRows(rows);
            assert(files.size() == 2);
            assert(files[0].catalogRows.size() == 2 && listsRow(files[0], "rekordbox", "11")
                   && listsRow(files[0], "engine", "22") && !files[0].spellingUnsure);
            assert(files[1].catalogRows.size() == 1 && listsRow(files[1], "onelibrary", "33")
                   && !files[1].spellingUnsure);
            std::cout << "two files under one key stay two OK\n";

            // A third spelling opening neither: which one it means is not known.
            auto three = rows;
            three.push_back(row("engine", "23", mixed, "Sorry", 200.0, 0));
            files = collapseCatalogRows(three);
            assert(files.size() == 3 && files[2].spellingUnsure && !files[0].spellingUnsure);
            std::cout << "a spelling that opens neither of two files stays apart, unsure OK\n";

            assert(application::spellingNamed({lower, upper}, upper) == std::optional<std::size_t>(1));
            assert(!application::spellingNamed({lower, upper}, mixed));
            std::cout << "a path names the file spelled like it OK\n";
        }

        // A path that cannot be looked at is never taken for the other one.
        const auto loop = folder / "loop.mp3";
        if (testing::makeUnlookable(loop)) {
            files = collapseCatalogRows({row("rekordbox", "11", pathToUtf8(loop), "Sorry", 200.0, 256),
                                         row("onelibrary", "33", pathToUtf8(folder / "LOOP.mp3"), "Sorry", 200.0, 256)});
            assert(files.size() == 2 && files[0].spellingUnsure && files[1].spellingUnsure);
            std::cout << "paths that cannot be looked at stay apart, unsure OK\n";
        }
        std::filesystem::remove_all(folder);
    }

    // A disk that folds case, holding two names the composed form of an accent
    // tells apart: a third spelling, listed by neither, gets "same" from both
    // (#434). The answers are given here, as no test disk gives them; the
    // files are there to be looked at.
    {
        const auto folder = testing::scratchRoot() / "seabass_collapse_third";
        std::filesystem::remove_all(folder);
        std::filesystem::create_directories(folder);
        std::vector<std::string> paths;
        for (const char *name : {"a.mp3", "A.mp3", "a.MP3"}) {
            std::ofstream(folder / name) << 'a';
            paths.push_back(pathToUtf8(folder / name));
        }
        const std::string &one = paths[0];
        const std::string &two = paths[1];
        const std::string &third = paths[2];
        const application::SameFile answers = [&](const std::string &a, const std::string &b) {
            return std::optional<bool>(a == third || b == third);
        };

        for (const auto &order : {std::vector<std::string>{one, two, third}, std::vector<std::string>{third, one, two},
                                  std::vector<std::string>{one, third, two}}) {
            const auto files = application::collapseCatalogRows({row("rekordbox", "11", order[0], "Sorry", 200.0, 256),
                                                                 row("onelibrary", "33", order[1], "Sorry", 200.0, 256),
                                                                 row("engine", "22", order[2], "Sorry", 200.0, 0)},
                                                                answers);
            // The two names stay two, and no file they could be is sure. Asked
            // last, the third spelling stands alone; else it is in the first
            // file.
            assert(files.size() == (order.back() == third ? 3 : 2));
            assert(std::all_of(files.begin(), files.end(), [](const Track &f) { return f.spellingUnsure; }));
        }
        std::cout << "a spelling taken for two files is unsure, in any order OK\n";

        assert(!application::spellingNamed({one, two}, third, answers));
        assert(application::spellingNamed({one, two}, third, [&](const std::string &a, const std::string &) {
                   return std::optional<bool>(a == two);
               }) == std::optional<std::size_t>(1));
        std::cout << "a path taken for two files names neither OK\n";
        std::filesystem::remove_all(folder);
    }

    // Genre (#368): the file's copy carries the first non-empty genre of
    // its rows; each row keeps the one its own catalog holds.
    {
        Track a = row("rekordbox", "11", "/stick/Contents/g.mp3", "Sorry", 200.0, 256);
        Track b = row("engine", "22", "/stick/Contents/g.mp3", "Sorry", 200.0, 0);
        Track c = row("onelibrary", "33", "/stick/Contents/g.mp3", "Sorry", 200.0, 256);
        b.genre = "Techno";
        c.genre = "House";
        const auto files = collapseCatalogRows({a, b, c});
        assert(files.size() == 1 && files[0].catalogRows.size() == 3);
        assert(files[0].genre == "Techno" && "the first non-empty one");
        for (const auto &r : files[0].catalogRows) {
            assert(r.genre == (r.format == "engine" ? "Techno" : r.format == "onelibrary" ? "House" : ""));
        }
        std::vector<Track> none = {a, a};
        none[1].format = "engine";
        none[1].sourceId = "22";
        assert(collapseCatalogRows(none)[0].genre.empty());
        // A row whose genre could not be read leaves the file's genre
        // unread, whichever row comes first and whatever the other gives.
        Track unread = a;
        unread.genreUnread = true;
        for (const bool unreadFirst : {true, false}) {
            const auto folded = unreadFirst ? collapseCatalogRows({unread, b}) : collapseCatalogRows({b, unread});
            assert(folded.size() == 1 && folded[0].genreUnread && folded[0].genre == "Techno"
                   && "a genre another row gives does not make it read");
        }
        assert(!collapseCatalogRows({a, b})[0].genreUnread);
        // #506: an artist, album or key one row could not read stays said
        // for the file, so Clean Up plans no fill over it.
        Track namesUnread = a;
        namesUnread.namesUnread = true;
        assert(collapseCatalogRows({b, namesUnread})[0].namesUnread);
        assert(!collapseCatalogRows({a, b})[0].namesUnread);
        Track keyUnread = a;
        keyUnread.keyUnread = true;
        assert(collapseCatalogRows({b, keyUnread})[0].keyUnread);
        assert(!collapseCatalogRows({a, b})[0].keyUnread);
        // #508: so do a comment and a cover one row could not read.
        Track commentUnread = a;
        commentUnread.commentUnread = true;
        assert(collapseCatalogRows({b, commentUnread})[0].commentUnread);
        assert(!collapseCatalogRows({a, b})[0].commentUnread);
        Track artworkUnread = a;
        artworkUnread.artworkUnread = true;
        assert(collapseCatalogRows({b, artworkUnread})[0].artworkUnread);
        assert(!collapseCatalogRows({a, b})[0].artworkUnread);
        // #644: a cover by either list of rekordbox's before Engine's,
        // whatever the order; Engine's where they have none.
        Track pdb = row("rekordbox", "1", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track plus = row("onelibrary", "2", "/stick/Contents/a.mp3", "Sorry", 200.0, 256);
        Track engine = row("engine", "3", "/stick/Contents/a.mp3", "Sorry", 200.0, 0);
        engine.artworkPath = "/stick/engine.jpg";
        assert(collapseCatalogRows({pdb, engine, plus})[0].artworkPath == "/stick/engine.jpg");
        assert(!collapseCatalogRows({pdb, engine, plus})[0].artworkByNumber);
        engine.artworkByNumber = true;
        assert(collapseCatalogRows({pdb, engine, plus})[0].artworkByNumber && collapseCatalogRows({engine})[0].artworkByNumber);
        plus.artworkPath = "/stick/plus.jpg";
        assert(collapseCatalogRows({pdb, engine, plus})[0].artworkPath == "/stick/plus.jpg");
        assert(collapseCatalogRows({engine, plus})[0].artworkPath == "/stick/plus.jpg");
        assert(!collapseCatalogRows({engine, plus})[0].artworkByNumber && !collapseCatalogRows({pdb, engine, plus})[0].artworkByNumber
               && "a list's cover is the song's");
        pdb.artworkPath = "/stick/pdb.jpg";
        assert(collapseCatalogRows({engine, pdb, plus})[0].artworkPath == "/stick/pdb.jpg");
        engine.artworkPath.clear();
        engine.artworkElsewhere = true;
        assert(!collapseCatalogRows({engine, plus})[0].artworkElsewhere);
        std::cout << "genre: first non-empty, each row keeps its own, unread kept OK\n";
    }

    return 0;
}
