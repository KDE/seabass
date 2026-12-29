// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Export Playlist to Another Stick (#347), end to end: two sticks made
// from copies of the anonymized fixture, a playlist of A prepared for B
// (preparePlaylistExport), its changes saved on B, and B read back in all
// three libraries. The fixture has no audio, so A gets a stand-in MP3 at
// each of the playlist's tracks, and the length and tags come from readers
// of this test's own (the export is what is tested, not TagLib).
// The fixture's playlists are not the same across its libraries, so A gets
// playlists of its own: "Seed Check" is exported to B first, which puts its
// two tracks on B in every library, and "Export Check" holds those two and
// two tracks only it has, all four in both rekordbox libraries of A. The
// anonymized analysis files name their tracks padded with spaces, and a
// few name another track; the test picks tracks whose files name them, and
// turns those spaces into zeros, padding a stick's files can have.
// 1. B without the playlist and without the tracks only it held: those are
//    to copy, the rest are on B already, nothing is asked.
// 2. The save: the playlist on B in A's order in every library; each copy
//    with A's rows, cues and analysis files; no track of B twice; A not
//    written.
// 3. B with the playlist now: asked, nothing staged; a new name answers
//    it, the save adds a playlist and no track, and Undo takes it away.
// 4. Undo of the first save: B as it was before it.
// 5. B with one of the playlist's own tracks under another name, title
//    and tempo: the matching does not take that file for it, the copy's
//    plan finds the very bytes on B, and the tempo that differs is asked about as for a track
//    found the same.
// 6.-8. A's analysis naming another track, part of B unread, A's
//    libraries holding other tracks: each said in the overview. The
//    library the playlist was picked in is the one exported. 6b (#509):
//    A's analysis naming the place its file had before it was found
//    moved: copied, the copy naming its place. 6c: naming a file no
//    library of A lists: left out. 6d: naming that place, made for a
//    file of another length: left out. 6e: that place a name this
//    computer cannot open: left out, and why.
// 9. A playlist inside a folder, B without the folder: B gains the folder
//    in every library, the playlist inside it; a playlist of B where the
//    folder would go asks for a new name.
// 10. A playlist title holding a "/": B gets that very title in every
//     library, no folder made of it.
// 11. A folder title holding a "/": B gets that folder, the playlist
//     inside it.
// 12. A playlist "AC/DC" and B with a folder AC holding DC: two things on
//     B, the overview says so, B's DC keeps what it held.
// 13. A title holding a ";" with Engine on B: a new name asked for on the
//     page, the suggested one without the ";"; a refused new name says
//     why. B without Engine asks nothing.
// 14. Two folders of one title on B where a folder would go: a new name
//     asked for; a new name B reads otherwise is said in the overview.
// 15. Adding to B's playlist, made where it is missing beside a folder
//     path that reads the same: the overview says so.
// 16. A ";" title that the folder question asks about first: the name
//     offered has no ";" either.
//     Not covered end to end: a new name refused because B's playlists
//     cannot be read (newNameUnreadable). Prepare reads B for the
//     export's own titles first and refuses an unreadable B there (case
//     17), so only a stick pulled between that read and the new name's
//     gets that far; the words are checked in playlist_export_rules_test.
// 17. B's playlists unreadable after its catalogs read: refused, the
//     library named as the page names it.
// 18. A's libraries written while the export is prepared, after they
//     were read: refused, nothing staged.

#include <QScopeGuard>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/imported_track.hpp"
#include "domain/matching_policy.hpp"
#include "domain/playlist_tracks_deletion.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/playlist_export_prepare.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "analysis_place_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "few_songs_fixture.hpp"
#include "nothing_else_running.hpp"
#include "unlookable.hpp"
#include "unread_engine_playlists_fixture.hpp"
#include <djinterop/djinterop.hpp>
#include <djinterop/engine/v3/engine_library.hpp>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

// As require(), and the cases after it still run: each of the last ones
// (#371) shows on its own whether it holds.
int failures = 0;
void expect(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

std::string key(const std::string &path)
{
    return application::normalizedPathKey(path);
}

// A's tracks by file, for the readers below.
std::map<std::string, domain::Track> sourceTracks;

class StandInProbe : public application::TrackMetadataProbe
{
public:
    std::optional<application::FileMetadata> read(const std::string &file) override
    {
        const auto found = sourceTracks.find(key(file));
        if (found == sourceTracks.end()) {
            return std::nullopt;
        }
        application::FileMetadata audio;
        audio.durationSeconds = found->second.durationSeconds > 0 ? found->second.durationSeconds : 180.0;
        audio.bitrate = found->second.bitrate > 0 ? found->second.bitrate : 320;
        audio.sampleRate = 44100;
        return audio;
    }
};

class StandInTags : public application::TrackTagReader
{
public:
    std::optional<domain::TrackTags> read(const std::string &file) override
    {
        if (sourceTracks.find(key(file)) == sourceTracks.end()) {
            return std::nullopt;
        }
        return domain::TrackTags{};
    }
};

std::vector<domain::PlaylistCatalog> readStick(const testing::EngineChangeStick &stick)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    StickCatalogRead read = readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
    require(read.failed.empty(), "every library on the stick reads");
    require(read.catalogs.rekordbox && read.catalogs.oneLibrary && read.catalogs.engine, "all three libraries are on the stick");
    std::vector<domain::PlaylistCatalog> catalogs;
    catalogs.push_back({"rekordbox", std::move(*read.catalogs.rekordbox)});
    catalogs.push_back({"onelibrary", std::move(*read.catalogs.oneLibrary)});
    catalogs.push_back({"engine", std::move(*read.catalogs.engine)});
    return catalogs;
}

// A file's place on its stick, from the stick's root.
std::string placeOf(const std::string &file, const fs::path &root)
{
    const std::string prefix = pathToGenericUtf8(root) + "/";
    const std::string generic = pathToGenericUtf8(pathFromUtf8(file));
    require(generic.rfind(prefix, 0) == 0, "a file of the stick is under its root");
    return generic.substr(prefix.size());
}

// The places of the playlist `name` in one library, in order, a repeat
// once (as the export puts it).
std::vector<std::string> playlistOf(const std::vector<domain::Track> &tracks, const std::string &name, const fs::path &root)
{
    std::multimap<int, std::string> byPosition;
    for (const auto &track : tracks) {
        for (const auto &membership : track.playlists) {
            if (membership.name == name) {
                byPosition.emplace(membership.position, placeOf(track.filePath, root));
            }
        }
    }
    std::vector<std::string> ordered;
    std::set<std::string> seen;
    for (const auto &[position, place] : byPosition) {
        if (seen.insert(key(place)).second) {
            ordered.push_back(place);
        }
    }
    return ordered;
}

struct Libraries
{
    std::vector<domain::Track> rekordbox;
    std::vector<domain::Track> oneLibrary;
    std::vector<domain::Track> engine;
};

Libraries readBack(const testing::EngineChangeStick &stick)
{
    return {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(),
            infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
            infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()};
}

std::map<std::string, std::vector<const domain::Track *>> byPlace(const std::vector<domain::Track> &tracks, const fs::path &root)
{
    std::map<std::string, std::vector<const domain::Track *>> rows;
    for (const auto &track : tracks) {
        if (!track.filePath.empty()) {
            rows[key(placeOf(track.filePath, root))].push_back(&track);
        }
    }
    return rows;
}

std::vector<double> cuePositions(const domain::Track &track)
{
    std::vector<double> at;
    for (const auto &cue : track.cues) {
        at.push_back(cue.positionMs);
        if (cue.isLoop) {
            at.push_back(cue.loopEndMs);
        }
    }
    std::sort(at.begin(), at.end());
    return at;
}

// What one library of B says of a track against what the same library of
// A says: the fields, the cues and the tempo.
void requireSameRow(const domain::Track &a, const domain::Track &b, const std::string &library)
{
    require(a.title == b.title && a.artist == b.artist && a.album == b.album, library + ": title, artist and album as on A");
    require(std::fabs(a.bpm - b.bpm) < 0.01, library + ": the tempo as on A");
    require(a.key == b.key, library + ": the key as on A");
    const auto atA = cuePositions(a);
    const auto atB = cuePositions(b);
    require(atA.size() == atB.size(), library + ": as many cues as on A (" + std::to_string(atA.size()) + " against "
                                          + std::to_string(atB.size()) + ")");
    for (std::size_t i = 0; i < atA.size(); ++i) {
        require(std::fabs(atA[i] - atB[i]) < 1.0, library + ": each cue where A has it");
    }
}

std::map<std::string, std::string> databaseBytes(const testing::EngineChangeStick &stick)
{
    return {{"export.pdb", testing::fileBytes(stick.pioneer / "rekordbox" / "export.pdb")},
            {"exportLibrary.db",
             testing::fileBytes(pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer))))},
            {"m.db", testing::fileBytes(stick.engine / "Database2" / "m.db")}};
}

PlaylistExportRequest requestFor(const testing::EngineChangeStick &a, const testing::EngineChangeStick &b,
                                 const std::string &playlist, StandInProbe &probe, StandInTags &tags)
{
    PlaylistExportRequest request;
    request.sourceRekordboxPath = a.pioneerPath();
    request.sourceEnginePath = a.enginePath();
    request.targetRekordboxPath = b.pioneerPath();
    request.targetEnginePath = b.enginePath();
    request.playlist = playlist;
    request.date = "2026-12-13";
    request.probe = &probe;
    request.tags = &tags;
    return request;
}

// Takes the cover off the track `id` in an export.pdb: its row's artwork id
// becomes 0, "none". False when no row of the tracks table has the id.
bool clearPdbCover(const fs::path &pdb, unsigned long id)
{
    std::string bytes = testing::fileBytes(pdb);
    const auto u16 = [&bytes](std::size_t at) {
        return static_cast<std::size_t>(static_cast<unsigned char>(bytes[at]) | static_cast<unsigned char>(bytes[at + 1]) << 8);
    };
    const auto u32 = [&u16](std::size_t at) { return u16(at) | u16(at + 2) << 16; };
    const std::size_t pageSize = u32(4);
    for (std::size_t page = pageSize; page + pageSize <= bytes.size(); page += pageSize) {
        if (u32(page + 8) != 0 || (static_cast<unsigned char>(bytes[page + 27]) & 0x40) != 0) {
            continue;  // not the tracks, or an index page
        }
        const std::size_t rows = u32(page + 24) & 0x1FFF;
        for (std::size_t row = 0; row < rows; ++row) {
            const std::size_t group = page + pageSize - row / 16 * 0x24;
            const std::size_t at = page + 40 + u16(group - 6 - 2 * (row % 16));
            if ((u16(group - 4) >> (row % 16) & 1) != 0 && u32(at + 72) == id) {
                bytes.replace(at + 28, 4, std::string(4, '\0'));
                std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
                return true;
            }
        }
    }
    return false;
}

PreparedPlaylistExport prepare(const PlaylistExportRequest &request, const testing::EngineChangeStick &b)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
    return preparePlaylistExport(request, application::CancellationToken::none());
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: playlist_export_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "playlist_export_home");
    const fs::path fewSongs = testing::fewSongsFixture(fixture, 15, 10);
    const testing::EngineChangeStick a = testing::makeEngineChangeStick(fewSongs, "playlist_export_a");
    const testing::EngineChangeStick b = testing::makeEngineChangeStick(fewSongs, "playlist_export_b");
    testing::levelImportCounter(b);

    // The playlist, made on A: the fixture's anonymized libraries share no
    // playlist (one name holds other tracks in each) and no track between
    // Engine and the two rekordbox libraries, so its tracks are ones both
    // rekordbox libraries list, in no playlist there; not in the fixture's
    // sorted order, so A's order shows. Two of them are held by a second
    // playlist too ("Seed Check"); B gets those through an export of that
    // playlist first, which puts them in all three of its libraries.
    const std::string playlist = "Export Check";
    const std::string seed = "Seed Check";
    const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    const QStringList rekordboxOnes{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
    std::vector<std::string> placesInOrder;
    std::vector<std::string> seedPlaces;
    {
        const std::vector<domain::PlaylistCatalog> fixtureCatalogs = readStick(a);
        std::map<std::string, std::set<std::string>> formatsOf;
        std::map<std::string, bool> inAPlaylist;
        std::map<std::string, std::string> placeOfKey;
        for (const auto &catalog : fixtureCatalogs) {
            for (const auto &track : catalog.tracks) {
                if (track.filePath.empty()) {
                    continue;
                }
                const std::string place = placeOf(track.filePath, a.root);
                formatsOf[key(place)].insert(catalog.format);
                placeOfKey.emplace(key(place), place);
                const bool ownAnalysis = catalog.format != "rekordbox" || track.analysisFile.empty() ||
                                         testing::analysisFilesName(a.root, track.analysisFile, "/" + place);
                inAPlaylist[key(place)] = inAPlaylist[key(place)] || !track.playlists.empty() || !ownAnalysis;
            }
        }
        std::vector<std::string> free;
        for (const auto &[k, formats] : formatsOf) {
            if (formats == std::set<std::string>{"onelibrary", "rekordbox"} && !inAPlaylist[k] && free.size() < 4) {
                free.push_back(placeOfKey[k]);
            }
        }
        require(free.size() == 4, "the fixture has four tracks in both rekordbox libraries and in no playlist");
        placesInOrder = {free[3], free[0], free[2], free[1]};
        seedPlaces = {free[1], free[0]};
    }
    const auto makePlaylist = [&](const std::string &name, const std::vector<std::string> &places) {
        std::vector<std::shared_ptr<PendingChange>> changes{std::make_shared<CreatePlaylistChange>(
            a.pioneerPath(), a.enginePath(), name, all, static_cast<int>(places.size()) + 1)};
        for (const std::string &place : places) {
            changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), name,
                                                                    pathToUtf8(a.root / pathFromUtf8(place)), QString(),
                                                                    rekordboxOnes));
        }
        const auto made = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(made.error.isEmpty() && made.skippedIds.isEmpty(), "A gets the playlist " + name);
    };
    makePlaylist(playlist, placesInOrder);
    // Every track of the playlist with its rows, before the seed holds two.
    const domain::PlaylistTracksDeletion whole = domain::planPlaylistTracksDeletion(readStick(a), key, playlist);
    require(whole.going.size() == 4 && whole.withoutFile == 0, "the playlist holds four tracks of its own");
    makePlaylist(seed, seedPlaces);
    const std::vector<domain::PlaylistCatalog> catalogsOfA = readStick(a);
    const domain::PlaylistTracksDeletion plan = domain::planPlaylistTracksDeletion(catalogsOfA, key, playlist);
    require(plan.going.size() == 2 && plan.staying.size() == 2 && plan.withoutFile == 0,
            "the playlist has two tracks of its own and two of the seed's");

    testing::zeroPadAnalysisPaths(a.pioneer, std::set<std::string>(placesInOrder.begin(), placesInOrder.end()));
    // A stand-in file at each of the playlist's tracks on A: a short LAME
    // MP3 of the test fixtures, whose lead-in is known, each with a tag of
    // its own, so that Engine's
    // copy can take the grid from A's analysis files.
    const fs::path standInAudio = fixture.parent_path() / "beat-click" / "beats-D-lame-44100.mp3";
    require(fs::is_regular_file(standInAudio), "the stand-in MP3 is in the fixtures");
    for (const auto &catalog : catalogsOfA) {
        for (const auto &track : catalog.tracks) {
            const bool inPlaylist = std::any_of(track.playlists.begin(), track.playlists.end(),
                                                [&](const auto &m) { return m.name == playlist; });
            if (!inPlaylist || track.filePath.empty()) {
                continue;
            }
            sourceTracks.emplace(key(track.filePath), track);
            const fs::path file = pathFromUtf8(track.filePath);
            if (!fs::exists(file)) {
                fs::create_directories(file.parent_path());
                fs::copy_file(standInAudio, file);
                // An ID3v1 tag naming the place, so that no two stand-ins
                // are the same file.
                std::string tag = "TAG" + placeOf(track.filePath, a.root);
                tag.resize(128, '\0');
                std::ofstream(file, std::ios::binary | std::ios::app) << tag;
            }
        }
    }

    StandInProbe probe;
    StandInTags tags;
    // The fixture's Engine library has a file of each of these tracks'
    // names under "Engine Library/Contents", another size: the matching
    // asks about those (Unsure), and copying answers it. What it found is
    // checked before: the tracks at `unsurePlaces` unsure, each with that
    // one file to choose, `same` found on B, `missing` to copy.
    const auto copyTheUnsure = [&](PlaylistExportRequest &request, PreparedPlaylistExport &prepared,
                                   const std::set<std::string> &unsurePlaces, int same, int missing) {
        std::set<std::string> unsure;
        int found = 0;
        int notOnB = 0;
        for (const auto &row : prepared.rows) {
            if (row.status == PlaylistExportRow::Status::Unsure) {
                const std::string place = placeOf(row.sourceFile, a.root);
                unsure.insert(place);
                const std::string engineCopy = pathToUtf8(b.root / "Engine Library" / pathFromUtf8(place));
                require(row.candidates.size() == 1 && key(row.candidates.front().first) == key(engineCopy),
                        "an unsure track has the Engine library's file of its name to choose: " + place);
                request.choices.unsure[row.sourceFile] = "copy";
            } else if (row.status == PlaylistExportRow::Status::OnTarget) {
                ++found;
            } else if (row.status == PlaylistExportRow::Status::Copy) {
                ++notOnB;
            }
        }
        require(unsure == unsurePlaces, "the tracks asked about are the ones the Engine library has a name of ("
                                            + std::to_string(unsure.size()) + " unsure)");
        require(found == same && notOnB == missing, "found on B " + std::to_string(found) + " (" + std::to_string(same)
                                                         + " expected), missing " + std::to_string(notOnB) + " ("
                                                         + std::to_string(missing) + " expected)");
        if (!request.choices.unsure.empty()) {
            std::cout << "  " << request.choices.unsure.size() << " unsure, copied\n";
            prepared = prepare(request, b);
        }
    };
    std::set<std::string> goingPlaces;
    for (const auto &track : plan.going) {
        goingPlaces.insert(placeOf(track.filePath, a.root));
    }

    // The songs in Engine's playlists do not read, on A or on B (#643): said,
    // and nothing prepared. A's playlist has its tracks in the rekordbox
    // libraries, which went in Engine's place; B's would have looked empty.
    for (const bool onA : {true, false}) {
        const std::string which = onA ? "A" : "B";
        testing::UnreadEnginePlaylists damage(onA ? a.db : b.db);
        const PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
        const PreparedPlaylistExport unread = prepare(request, b);
        expect(unread.refusal.find(onA ? "playlists of this stick's Engine Library could not be read"
                                       : "playlists of the other stick's Engine Library could not be read")
                       != std::string::npos
                   && unread.refusal.find(onA ? "was not exported" : "nothing was exported") != std::string::npos,
               which + "'s Engine playlists do not read: refused, not \"" + unread.refusal + "\"");
        expect(unread.rows.empty() && !unread.staged && unread.staging.changes.empty(),
               which + "'s Engine playlists do not read: nothing is prepared");
        // Picked in a library that reads, A's Engine library holds nothing up
        // (#647): the four go, and what was not compared is said. B's still does.
        for (const char *picked : {"rekordbox", "onelibrary", "engine"}) {
            PlaylistExportRequest from = request;
            from.sourceFormat = picked;
            const PreparedPlaylistExport one = prepare(from, b);
            const std::string what = which + "'s Engine playlists do not read, picked in " + picked;
            const bool goesOn = onA && from.sourceFormat != "engine";
            expect(one.refusal.empty() == goesOn && one.rows.size() == (goesOn ? 4u : 0u),
                   what + (goesOn ? ": goes on, not \"" : ": refused, not \"") + one.refusal + "\"");
            const auto said = std::count_if(one.warnings.begin(), one.warnings.end(), [](const std::string &warning) {
                return warning.find("was not compared with Engine DJ's version") != std::string::npos
                    && warning.find("can go on") != std::string::npos && warning.find("Nothing was changed") == std::string::npos;
            });
            expect(said == (goesOn ? 1 : 0), what + ": what was not compared is said once, and only there");
            expect(std::none_of(one.warnings.begin(), one.warnings.end(),
                                [](const std::string &warning) { return warning.find("Engine DJ 0") != std::string::npos; }),
                   what + ": Engine's playlist is not told as empty");
        }
        damage.putBack();
        // Nor do the names of A's Engine playlists: the same.
        if (onA) {
            testing::UnreadEnginePlaylists names(a.db, /*namesToo=*/true);
            for (const char *picked : {"rekordbox", "onelibrary", "engine"}) {
                PlaylistExportRequest from = request;
                from.sourceFormat = picked;
                const PreparedPlaylistExport one = prepare(from, b);
                const bool goesOn = from.sourceFormat != "engine";
                expect(one.refusal.empty() == goesOn && one.rows.size() == (goesOn ? 4u : 0u),
                       std::string("A's Engine playlists have no names either, picked in ") + picked
                           + (goesOn ? ": goes on, not \"" : ": refused, not \"") + one.refusal + "\"");
                expect(std::any_of(one.warnings.begin(), one.warnings.end(),
                                   [](const std::string &warning) {
                                       return warning.find("was not compared with Engine DJ's version") != std::string::npos;
                                   })
                           == goesOn,
                       std::string("A's Engine playlists have no names either, said where it goes on, picked in ") + picked);
            }
            names.putBack();
        }
        const PreparedPlaylistExport again = prepare(request, b);
        expect(again.refusal.empty() && again.rows.size() == 4,
               which + "'s Engine playlists read again: prepared, not \"" + again.refusal + "\"");
    }
    std::cout << "Engine's playlists that do not read: no export done\n";

    const auto loseTheFour = [&] {
        std::vector<DeleteTracksChange::Entry> entries;
        for (const auto &track : whole.going) {
            DeleteTracksChange::Entry entry{track.filePath, track.title, track.artist, track.rows};
            for (auto &row : entry.rows) {
                row.filePath = pathToUtf8(b.root / pathFromUtf8(placeOf(row.filePath, a.root)));
            }
            entry.filePath = pathToUtf8(b.root / pathFromUtf8(placeOf(track.filePath, a.root)));
            for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
                if (std::none_of(entry.rows.begin(), entry.rows.end(), [&](const auto &row) { return row.format == format; })) {
                    domain::Track row;
                    row.format = format;
                    row.filePath = entry.filePath;
                    entry.rows.push_back(row);
                    entry.standIns.push_back(format);
                }
            }
            entries.push_back(std::move(entry));
        }
        const auto removed = testing::saveChanges(
            {std::make_shared<DeleteTracksChange>(b.pioneerPath(), b.enginePath(), std::move(entries))},
            b.pioneerPath(), b.enginePath());
        require(removed.error.isEmpty() && removed.skippedIds.isEmpty(), "B loses the four tracks");
    };

    // B as it is without them and without the export's playlist, kept for
    // cases 19 on.
    const fs::path bareB = b.root.parent_path() / "b-bare";
    fs::remove_all(bareB);
    const QStringList allLibraries{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    const auto bareAgain = [&] {
        fs::remove_all(b.root);
        fs::copy(bareB, b.root, fs::copy_options::recursive);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
    };

    // B without any of the four tracks, then with the seed's two in all
    // three libraries.
    {
        loseTheFour();
        fs::copy(b.root, bareB, fs::copy_options::recursive);

        PlaylistExportRequest seeding = requestFor(a, b, seed, probe, tags);
        PreparedPlaylistExport seeded = prepare(seeding, b);
        copyTheUnsure(seeding, seeded, std::set<std::string>(seedPlaces.begin(), seedPlaces.end()), 0, 0);
        require(seeded.refusal.empty() && seeded.openQuestions == 0 && seeded.toCopy == 2,
                "the seed's two tracks are to copy to B");
        const auto saved = testing::saveChanges(seeded.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(),
                "the seed saves on B: " + saved.error.toStdString() + " skipped " + saved.skippedIds.join(QStringLiteral(", ")).toStdString());
        const Libraries onB = readBack(b);
        require(playlistOf(onB.engine, seed, b.root) == seedPlaces, "B has the seed in all three libraries");
        require(playlistOf(onB.rekordbox, playlist, b.root).empty() && playlistOf(onB.engine, playlist, b.root).empty(),
                "B has no playlist of the export's name");
    }

    const Libraries onABefore = readBack(a);
    const std::vector<std::string> expected = placesInOrder;
    require(playlistOf(onABefore.rekordbox, playlist, a.root) == expected, "A's export.pdb has A's order");
    require(playlistOf(onABefore.oneLibrary, playlist, a.root) == expected, "A's OneLibrary has A's order");
    require(playlistOf(onABefore.engine, playlist, a.root).empty(), "A's Engine library has the playlist empty");
    const auto aBytes = databaseBytes(a);
    const auto bBytesBefore = databaseBytes(b);
    const Libraries onBBefore = readBack(b);

    // 1. What the export comes to.
    PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
    PreparedPlaylistExport prepared = prepare(request, b);
    require(prepared.refusal.empty(), "the export is not refused: " + prepared.refusal);
    require(!prepared.playlistExists, "B has no playlist of that name");
    copyTheUnsure(request, prepared, goingPlaces, static_cast<int>(plan.staying.size()), 0);
    require(prepared.openQuestions == 0 && prepared.staged, "nothing is asked and the export is staged");
    require(prepared.toCopy == static_cast<int>(plan.going.size()),
            "the tracks only the playlist held are to copy (" + std::to_string(prepared.toCopy) + ")");
    require(prepared.onTarget == static_cast<int>(plan.staying.size()), "the tracks another playlist holds are on B (" + std::to_string(prepared.onTarget) + " of "
                + std::to_string(plan.staying.size()) + ")");
    require(prepared.differing == 0 && prepared.leftOut == 0, "none differs, none is left out");
    require(prepared.bytesToCopy > 0 && prepared.freeBytes > 0, "the size to copy and B's room are known");
    std::cout << "case 1 (" << prepared.toCopy << " to copy, " << prepared.onTarget << " on B, nothing asked) OK\n";

    // 2. The save.
    const auto saved = testing::saveChanges(prepared.staging.changes, b.pioneerPath(), b.enginePath());
    require(saved.error.isEmpty(), "the export saves: " + saved.error.toStdString());
    require(saved.skippedIds.isEmpty(), "no change of the export is skipped");
    require(databaseBytes(a) == aBytes, "nothing of A is written");
    const Libraries onB = readBack(b);
    require(playlistOf(onB.rekordbox, playlist, b.root) == expected, "B's export.pdb has the playlist in A's order");
    require(playlistOf(onB.oneLibrary, playlist, b.root) == expected, "B's OneLibrary has the playlist in A's order");
    require(playlistOf(onB.engine, playlist, b.root) == expected, "B's Engine library has the playlist in A's order");
    // Every library of B is held against A's export.pdb row the export
    // reads: A's Engine library does not list these tracks, and the
    // fixture anonymized A's OneLibrary on its own, so its titles are not
    // those of A's export.pdb.
    const std::pair<const std::vector<domain::Track> *, const std::vector<domain::Track> *> pairs[] = {
        {&onABefore.rekordbox, &onB.rekordbox}, {&onABefore.rekordbox, &onB.oneLibrary}, {&onABefore.rekordbox, &onB.engine}};
    const std::vector<domain::Track> *before[] = {&onBBefore.rekordbox, &onBBefore.oneLibrary, &onBBefore.engine};
    const char *names[] = {"export.pdb", "OneLibrary", "Engine DJ"};
    for (int library = 0; library < 3; ++library) {
        const auto rowsOfA = byPlace(*pairs[library].first, a.root);
        const auto rowsOfB = byPlace(*pairs[library].second, b.root);
        const auto rowsOfBBefore = byPlace(*before[library], b.root);
        require(pairs[library].second->size() == before[library]->size() + plan.going.size(),
                std::string(names[library]) + ": one row more for each copy, none for a track B had");
        for (const std::string &place : expected) {
            const auto atA = rowsOfA.find(key(place));
            const auto atB = rowsOfB.find(key(place));
            require(atA != rowsOfA.end() && atA->second.size() == 1, std::string(names[library]) + ": A lists the track once");
            require(atB != rowsOfB.end() && atB->second.size() == 1, std::string(names[library]) + ": B lists the track once");
            requireSameRow(*atA->second.front(), *atB->second.front(), names[library]);
            if (rowsOfBBefore.count(key(place)) == 0) {
                require(testing::fileBytes(b.root / pathFromUtf8(place)) == testing::fileBytes(a.root / pathFromUtf8(place)),
                        "a copy's file is A's byte for byte");
            }
        }
    }
    // The rest of a copy's analysis: rekordbox's analysis files as A has
    // them.
    {
        const auto rowsOfA = byPlace(onABefore.rekordbox, a.root);
        const auto rowsOfB = byPlace(onB.rekordbox, b.root);
        const auto engineOfB = byPlace(onB.engine, b.root);
        int analysed = 0;
        for (const auto &track : plan.going) {
            const std::string place = key(placeOf(track.filePath, a.root));
            const domain::Track &ra = *rowsOfA.at(place).front();
            const domain::Track &rb = *rowsOfB.at(place).front();
            require(!ra.analysisFile.empty(), "A's copy names its analysis file");
            require(!rb.analysisFile.empty(), "a copy names its analysis file");
            // In the folder the players compute from its path on B (#550),
            // wherever A has it.
            {
                const std::string onB = "/" + placeOf(rb.filePath, b.root);
                const std::string folder = infrastructure::rekordbox::anlzFolderFor(onB);
                require(rb.analysisFile.substr(0, rb.analysisFile.rfind('/')) == folder,
                        "a copy's analysis is in the folder of its path on B: " + rb.analysisFile + ", not in " + folder);
            }
            const fs::path analysisOfA = a.root / pathFromUtf8(ra.analysisFile).relative_path();
            const fs::path analysisOfB = b.root / pathFromUtf8(rb.analysisFile).relative_path();
            for (const char *extension : {".DAT", ".EXT", ".2EX"}) {
                const fs::path fromA = fs::path(analysisOfA).replace_extension(extension);
                const fs::path onToB = fs::path(analysisOfB).replace_extension(extension);
                if (fs::exists(fromA)) {
                    require(fs::exists(onToB) && testing::fileBytes(fromA) == testing::fileBytes(onToB),
                            std::string("a copy's ") + extension + " is A's");
                    ++analysed;
                }
            }
            // The grid and overview Engine takes from rekordbox's previews
            // (as Create Engine Library does), and the anonymized fixture's
            // analysis files carry none: the copy has its Engine row and
            // cues, and no grid made up without them.
            const auto performance = testing::sqlRows(
                b.db, "SELECT beatData IS NULL, overviewWaveFormData IS NULL FROM PerformanceData WHERE trackId = "
                          + engineOfB.at(place).front()->sourceId);
            require(performance.size() == 1 && performance.front() == std::vector<std::string>{"1", "1"},
                    "a copy has its Engine performance row, with no grid where A's analysis has no preview");
        }
        require(analysed > 0, "the copies carry analysis files");
        std::cout << "  " << analysed << " analysis files copied as A has them\n";
    }
    std::cout << "case 2 (the playlist on B in A's order in every library; copies with A's rows, cues and "
                 "analysis files; no track twice; A not written) OK\n";

    // 3. B with the playlist now: asked, then a playlist of another name
    // with no track added.
    {
        const Libraries before = readBack(b);
        const auto bBytesWithPlaylist = databaseBytes(b);
        PlaylistExportRequest again = requestFor(a, b, playlist, probe, tags);
        PreparedPlaylistExport asked = prepare(again, b);
        require(asked.refusal.empty() && asked.playlistExists, "B has the playlist: asked");
        require(asked.openQuestions >= 1 && !asked.staged, "nothing is staged while it is asked");
        require(asked.onTarget == static_cast<int>(expected.size()) && asked.toCopy == 0, "every track is on B");
        again.choices.existing = PlaylistExportChoices::Existing::NewName;
        again.choices.newName = "Exported Copy";
        asked = prepare(again, b);
        require(asked.openQuestions == 0 && asked.staged && asked.targetPlaylist == "Exported Copy",
                "a new name answers it");
        const auto savedAgain = testing::saveChanges(asked.staging.changes, b.pioneerPath(), b.enginePath());
        require(savedAgain.error.isEmpty() && savedAgain.skippedIds.isEmpty(),
                "the second export saves: " + savedAgain.error.toStdString());
        const Libraries after = readBack(b);
        require(after.rekordbox.size() == before.rekordbox.size() && after.oneLibrary.size() == before.oneLibrary.size()
                    && after.engine.size() == before.engine.size(),
                "no track is added to B");
        require(playlistOf(after.rekordbox, "Exported Copy", b.root) == expected
                    && playlistOf(after.oneLibrary, "Exported Copy", b.root) == expected
                    && playlistOf(after.engine, "Exported Copy", b.root) == expected,
                "the new playlist has A's tracks in A's order in every library");
        require(playlistOf(after.rekordbox, playlist, b.root) == expected
                    && playlistOf(after.engine, playlist, b.root) == expected,
                "the first playlist is as it was");
        const auto undone = testing::undoSave(savedAgain, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo of the second export runs: " + undone.error.toStdString());
        require(databaseBytes(b) == bBytesWithPlaylist, "Undo takes the second playlist away again");
    }
    std::cout << "case 3 (the name taken on B: asked, then a new playlist with no track added, undone) OK\n";

    // 4. Undo.
    {
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo runs: " + undone.error.toStdString());
        require(databaseBytes(b) == bBytesBefore, "B's libraries are as they were before the export");
        for (const auto &track : plan.going) {
            require(!fs::exists(b.root / pathFromUtf8(placeOf(track.filePath, a.root))), "no copied file stays on B");
        }
        require(databaseBytes(a) == aBytes, "A is still as it was");
    }
    std::cout << "case 4 (Undo: B as before the export) OK\n";

    // 5. The very bytes of a track on B under another name, with another
    //    title and tempo: the matching does not take that file for it,
    //    the copy's plan finds it on B, and what B's rows say of it is compared as
    //    for a track found the same.
    {
        const domain::Track &onA = sourceTracks.at(key(plan.going.front().filePath));
        require(onA.bpm > 0.0, "the track has a tempo on A");
        domain::TrackTags tags5;
        tags5.title = "Renamed Copy";
        tags5.artist = "Someone Else";
        tags5.bpm = onA.bpm + 7.0;
        domain::AudioFormat audio;
        audio.durationSeconds = 180.0;
        audio.bitrate = 320;
        audio.sampleRateHz = 44100;
        const std::string renamedPlace = "/Contents/Elsewhere/renamed copy.mp3";
        const auto placed = testing::saveChanges(
            {std::make_shared<ImportTrackChange>(onA.filePath, pathToQString(b.root), b.pioneerPath(), b.enginePath(),
                                                 domain::describeImportedTrack(tags5, audio, renamedPlace, "2026-12-13"), all, 1)},
            b.pioneerPath(), b.enginePath());
        require(placed.error.isEmpty() && placed.skippedIds.isEmpty(),
                "B gets the track under another name: " + placed.error.toStdString());

        PlaylistExportRequest renamed = requestFor(a, b, playlist, probe, tags);
        PreparedPlaylistExport asked = prepare(renamed, b);
        require(asked.refusal.empty() && !asked.playlistExists, "the export is not refused");
        // The renamed file is no candidate: another name, another title.
        copyTheUnsure(renamed, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
        require(asked.differing == 1 && asked.openQuestions == 1 && !asked.staged,
                "the track B has under another name differs and is asked about (" + std::to_string(asked.differing)
                    + " differing, " + std::to_string(asked.openQuestions) + " asked)");
        require(asked.toCopy == 1 && asked.onTarget == 2, "the other track is to copy, the seed's two are on B");
        const auto differing = std::find_if(asked.rows.begin(), asked.rows.end(), [&](const PlaylistExportRow &row) {
            return row.status == PlaylistExportRow::Status::Differs;
        });
        require(differing != asked.rows.end() && key(differing->sourceFile) == key(onA.filePath)
                    && key(differing->targetFile) == key(pathToUtf8(b.root / pathFromUtf8(renamedPlace.substr(1))))
                    && differing->reason.find("tempo") != std::string::npos,
                "the row names B's file and says the tempo differs");
        renamed.choices.differing[differing->sourceFile] = true;
        asked = prepare(renamed, b);
        require(asked.openQuestions == 0 && asked.staged && asked.differing == 1, "keeping B's answers it");

        const auto undone = testing::undoSave(placed, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo of the renamed track runs: " + undone.error.toStdString());
        require(databaseBytes(b) == bBytesBefore, "B's libraries are as they were before the export");
    }
    std::cout << "case 5 (the same bytes on B under another name, the tempo other: asked as differing) OK\n";

    // 6. A track whose analysis files on A name another track of A: it is
    //    not copied, and the row says why, before anything is saved.
    // 6b. (#509) The same files naming a place where no file is and that no
    //    library of A names, as they do once Library Health found the file
    //    moved and pointed its rows at it: copied like any other, the
    //    copy's analysis files naming its place, A's left as they were.
    // 6c. Naming a file of A that no library lists: not copied, as the
    //    analysis may well be that file's.
    {
        const std::string going = plan.going.front().filePath;
        const std::string goingPlace = placeOf(going, a.root);
        const auto rowsOfA = byPlace(onABefore.rekordbox, a.root);
        const domain::Track &ra = *rowsOfA.at(key(goingPlace)).front();
        const std::string stem = pathToUtf8((a.root / pathFromUtf8(ra.analysisFile).relative_path()).replace_extension());
        std::map<fs::path, std::string> originals;
        for (const char *extension : {".DAT", ".EXT", ".2EX"}) {
            const fs::path file = pathFromUtf8(stem + extension);
            if (fs::exists(file)) {
                originals[file] = testing::fileBytes(file);
            }
        }
        require(originals.count(pathFromUtf8(stem + ".DAT")) == 1, "A's track has a .DAT");
        // New files put in place: A's analysis files are hard links to
        // the committed fixture's.
        const auto putInPlace = [&](const fs::path &file, const std::string &content) {
            const fs::path rewritten = fs::path(file).concat(".rewritten");
            std::ofstream(rewritten, std::ios::binary | std::ios::trunc) << content;
            fs::rename(rewritten, file);
        };
        // Every analysis file of the track naming `place` ("/Contents/...",
        // ASCII), each section other than its path as it was.
        const auto nameIn = [&](const std::string &place) {
            std::string section = "PPTH";
            const auto be32 = [&section](std::uint32_t value) {
                for (int shift = 24; shift >= 0; shift -= 8) {
                    section.push_back(static_cast<char>((value >> shift) & 0xFF));
                }
            };
            const std::uint32_t length = static_cast<std::uint32_t>(place.size() * 2 + 2);
            be32(16);
            be32(16 + length);
            be32(length);
            for (const char c : place) {
                section.push_back('\0');
                section.push_back(c);
            }
            section.append(2, '\0');
            for (const auto &[file, bytes] : originals) {
                auto parsed = infrastructure::rekordbox::AnlzFile::fromBytes(bytes, pathToUtf8(file));
                bool named = false;
                for (auto &one : parsed.sections) {
                    if (one.rawBytes.compare(0, 4, "PPTH") == 0) {
                        one.rawBytes = section;
                        named = true;
                    }
                }
                require(named, "each analysis file of the track has a path");
                putInPlace(file, parsed.toBytes());
            }
        };
        const auto putBack = [&] {
            for (const auto &[file, bytes] : originals) {
                putInPlace(file, bytes);
            }
        };
        const auto rowOf = [&](const PreparedPlaylistExport &asked) {
            const auto row = std::find_if(asked.rows.begin(), asked.rows.end(),
                                          [&](const PlaylistExportRow &one) { return key(one.sourceFile) == key(going); });
            require(row != asked.rows.end(), "the track has a row");
            return *row;
        };

        // 6.
        std::string otherPlace;
        for (const auto &[k, rows] : rowsOfA) {
            const std::string place = placeOf(rows.front()->filePath, a.root);
            if (k != key(goingPlace) && goingPlaces.count(place) == 0 && place.rfind("Contents/", 0) == 0) {
                otherPlace = place;
                break;
            }
        }
        require(!otherPlace.empty(), "A has another track");
        nameIn("/" + otherPlace);
        {
            PlaylistExportRequest foreign = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(foreign, b);
            copyTheUnsure(foreign, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            require(row.status == PlaylistExportRow::Status::LeftOut && row.reason.find("analysis file") != std::string::npos,
                    "the track whose analysis names another track is left out, and says so");
            expect(row.reason.find("Analyse the track again, then export the playlist again") != std::string::npos,
                    "6: and what to do about it: " + row.reason);
            require(asked.leftOut == 1 && asked.toCopy == static_cast<int>(plan.going.size()) - 1,
                    "the other copies go ahead");
        }
        std::cout << "case 6 (A's analysis file naming another track: left out with the reason) OK\n";

        // 6b.
        const std::string formerPlace = "/Contents/Moved Away/" + pathToUtf8(pathFromUtf8(goingPlace).filename());
        require(!fs::exists(a.root / pathFromUtf8(formerPlace.substr(1))) && rowsOfA.count(key(formerPlace.substr(1))) == 0,
                "no file and no row of A at the place the file had");
        nameIn(formerPlace);
        std::map<fs::path, std::string> renamed;
        for (const auto &[file, bytes] : originals) {
            renamed[file] = testing::fileBytes(file);
        }
        {
            PlaylistExportRequest found = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(found, b);
            copyTheUnsure(found, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            if (row.status == PlaylistExportRow::Status::LeftOut) {
                std::cerr << "6b: left out: " << row.reason << "\n";
            }
            const bool copying = row.status == PlaylistExportRow::Status::Copy
                                 || (row.status == PlaylistExportRow::Status::Unsure && row.choice == "copy");
            require(copying && asked.leftOut == 0 && asked.toCopy == static_cast<int>(plan.going.size()) && asked.staged,
                    "6b: the track whose file was found again is copied like the others (left out "
                        + std::to_string(asked.leftOut) + ", to copy " + std::to_string(asked.toCopy) + ")");
            const auto savedFound = testing::saveChanges(asked.staging.changes, b.pioneerPath(), b.enginePath());
            require(savedFound.error.isEmpty() && savedFound.skippedIds.isEmpty(),
                    "6b: the export saves: " + savedFound.error.toStdString());
            const Libraries onBFound = readBack(b);
            const auto rowsOfB = byPlace(onBFound.rekordbox, b.root);
            require(rowsOfB.count(key(goingPlace)) == 1, "6b: B has the track");
            const domain::Track &rb = *rowsOfB.at(key(goingPlace)).front();
            const std::string copyStem =
                pathToUtf8((b.root / pathFromUtf8(rb.analysisFile).relative_path()).replace_extension());
            int named = 0;
            for (const auto &[file, bytes] : originals) {
                const fs::path copy = pathFromUtf8(copyStem) += file.extension();
                require(fs::exists(copy), "6b: the copy has each of A's analysis files: " + pathToUtf8(copy));
                const std::string copied = testing::fileBytes(copy);
                require(testing::analysisPlace(copied) == "/" + goingPlace,
                        "6b: the copy's " + pathToUtf8(file.extension()) + " names the place: "
                            + testing::analysisPlace(copied));
                named += 1;
            }
            require(named == static_cast<int>(originals.size()), "6b: every analysis file checked");
            for (const auto &[file, bytes] : renamed) {
                require(testing::fileBytes(file) == bytes, "6b: A's analysis files are not written");
            }
            const auto undone = testing::undoSave(savedFound, b.pioneerPath(), b.enginePath());
            require(undone.error.isEmpty() && databaseBytes(b) == bBytesBefore, "6b: Undo takes it away again");
        }
        std::cout << "case 6b (A's analysis files naming the place the file had before it was found: copied, the "
                     "copy naming its place) OK\n";

        // 6c.
        const fs::path unlisted = a.root / "Contents" / "Moved Away" / pathFromUtf8(goingPlace).filename();
        fs::create_directories(unlisted.parent_path());
        fs::copy_file(going, unlisted);
        {
            PlaylistExportRequest kept = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(kept, b);
            copyTheUnsure(kept, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            require(row.status == PlaylistExportRow::Status::LeftOut && row.reason.find("analysis file") != std::string::npos,
                    "6c: a file no library lists at the place they name: left out, and says so");
        }
        fs::remove_all(unlisted.parent_path());
        putBack();
        std::cout << "case 6c (A's analysis files naming a file no library lists: left out) OK\n";

        // 6d. Naming the place the file had, but made for a file of another
        //     length (its scroll waveform, 150 entries a second): another
        //     version's analysis, left out. Of the length the file has:
        //     copied.
        const fs::path extFile = pathFromUtf8(stem + ".EXT");
        require(originals.count(extFile) == 1, "A's track has an .EXT");
        const auto withWaveform = [&](double seconds) {
            auto parsed = infrastructure::rekordbox::AnlzFile::fromBytes(testing::fileBytes(extFile), "the .EXT");
            std::erase_if(parsed.sections, [](const auto &one) { return one.rawBytes.compare(0, 4, "PWV3") == 0; });
            const auto entries = static_cast<std::uint32_t>(std::lround(seconds * 150.0));
            std::string section = "PWV3";
            for (const std::uint32_t value : {24u, 24u + entries, 1u, entries, 0x00960000u}) {
                for (int shift = 24; shift >= 0; shift -= 8) {
                    section.push_back(static_cast<char>((value >> shift) & 0xFF));
                }
            }
            section.append(entries, '\x05');
            parsed.sections.push_back({0x50575633, section});
            putInPlace(extFile, parsed.toBytes());
        };
        const std::optional<application::FileMetadata> audio = probe.read(going);
        require(audio && audio->durationSeconds > 0, "the stand-in file has a length");
        nameIn(formerPlace);
        withWaveform(audio->durationSeconds + 30.0);
        {
            PlaylistExportRequest longer = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(longer, b);
            copyTheUnsure(longer, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            expect(row.status == PlaylistExportRow::Status::LeftOut && row.reason.find("of another file") != std::string::npos,
                    "6d: analysis files of a file 30 s longer than the one found again: left out, and says so ("
                        + row.reason + ")");
        }
        withWaveform(audio->durationSeconds);
        {
            PlaylistExportRequest same = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(same, b);
            copyTheUnsure(same, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            const bool copying = row.status == PlaylistExportRow::Status::Copy
                                 || (row.status == PlaylistExportRow::Status::Unsure && row.choice == "copy");
            require(copying, "6d: of the length the file has: copied (" + row.reason + ")");
        }
        putBack();
        std::cout << "case 6d (A's analysis files naming the place the file had, of another length: left out) OK\n";

        // 6e. That place a name a Mac lists and cannot open: whether a file
        //     is there is not known, so the track is left out, saying why.
        nameIn(formerPlace);
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return path.filename() == pathFromUtf8(formerPlace).filename()
                    && path.parent_path().filename() == fs::path("Moved Away")
                ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        {
            const auto noDoubt = qScopeGuard([] { infrastructure::doubtAboutNameForTesting = {}; });
            PlaylistExportRequest doubted = requestFor(a, b, playlist, probe, tags);
            PreparedPlaylistExport asked = prepare(doubted, b);
            copyTheUnsure(doubted, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
            const PlaylistExportRow row = rowOf(asked);
            expect(row.status == PlaylistExportRow::Status::LeftOut
                        && row.reason.find("could not be checked, because") != std::string::npos
                        && row.reason.find("then export the playlist again") != std::string::npos,
                    "6e: the place they name a name this computer cannot open: left out, saying why and what to do ("
                        + row.reason + ")");
        }
        putBack();
        std::cout << "case 6e (A's analysis files naming a place this computer cannot open: left out, and why) OK\n";
    }

    // 7. Part of B that the walk could not read, and a file in it at the
    //    place a copy goes to that no library of B lists: the overview
    //    warns, and the row is left out with the reason, so the save is
    //    not refused as a whole. The walk is a stand-in that leaves the
    //    file out and says it is incomplete, as a folder that cannot be
    //    read would make it (no permission is taken away to do so).
    {
        const std::string going = plan.going.front().filePath;
        const fs::path hidden = b.root / pathFromUtf8(placeOf(going, a.root));
        require(!fs::exists(hidden), "B has no file at the copy's place");
        fs::path firstMade = hidden.parent_path();
        while (!fs::exists(firstMade.parent_path())) {
            firstMade = firstMade.parent_path();
        }
        const bool madeFolder = !fs::exists(firstMade);
        fs::create_directories(hidden.parent_path());
        std::ofstream(hidden, std::ios::binary) << "something of B's own, in no library";

        PlaylistExportRequest unread = requestFor(a, b, playlist, probe, tags);
        bool walked = false;
        unread.walk = [&](const std::string &root, const application::CancellationToken &cancel) {
            walked = true;
            auto result = infrastructure::cleanup::walkAudioFiles(root, cancel, infrastructure::cleanup::LinkedRoot::Follow);
            std::erase_if(result.files, [&](const auto &file) { return key(file.filePath) == key(pathToUtf8(hidden)); });
            result.incomplete = true;
            return result;
        };
        PreparedPlaylistExport asked = prepare(unread, b);
        require(walked, "the stand-in walk is the one used");
        copyTheUnsure(unread, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
        require(std::any_of(asked.warnings.begin(), asked.warnings.end(),
                            [](const std::string &warning) { return warning.find("could not be read") != std::string::npos; }),
                "the overview says part of B could not be read");
        const auto row = std::find_if(asked.rows.begin(), asked.rows.end(),
                                      [&](const PlaylistExportRow &one) { return key(one.sourceFile) == key(going); });
        require(row != asked.rows.end() && row->status == PlaylistExportRow::Status::LeftOut
                    && row->reason.find("another file at") != std::string::npos,
                "the track whose place on B is taken by a file nothing knew of is left out, and says so");
        require(asked.leftOut == 1 && asked.toCopy == static_cast<int>(plan.going.size()) - 1 && asked.staged,
                "the other copies are staged");
        require(std::none_of(asked.staging.changes.begin(), asked.staging.changes.end(),
                             [&](const auto &change) {
                                 const auto *import = dynamic_cast<const ImportTrackChange *>(change.get());
                                 return import != nullptr && key(import->sourceFile()) == key(going);
                             }),
                "no change copies the track left out");

        fs::remove(hidden);
        if (madeFolder) {
            fs::remove_all(firstMade);
        }
    }
    std::cout << "case 7 (part of B not read, a file at a copy's place: warned, that row left out) OK\n";

    // 7b. A file at the copy's place on B that this Mac lists and cannot
    //     open, or A's own file one it cannot tell from another (#477): that
    //     row is left out with the reason.
    for (const bool onB : {true, false}) {
        const std::string going = plan.going.front().filePath;
        const fs::path doubted = onB ? b.root / pathFromUtf8(placeOf(going, a.root)) : pathFromUtf8(going);
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return key(pathToUtf8(path)) == key(pathToUtf8(doubted))
                ? infrastructure::nameTroubleCode(onB ? infrastructure::NameTrouble::Unopenable : infrastructure::NameTrouble::Twins)
                : std::error_code();
        };
        PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
        PreparedPlaylistExport asked = prepare(request, b);
        copyTheUnsure(request, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
        infrastructure::doubtAboutNameForTesting = nullptr;
        const auto row = std::find_if(asked.rows.begin(), asked.rows.end(),
                                      [&](const PlaylistExportRow &one) { return key(one.sourceFile) == key(going); });
        require(row != asked.rows.end() && row->status == PlaylistExportRow::Status::LeftOut
                    && row->reason.find(onB ? "the other stick has a file at /" : "cannot tell them apart") != std::string::npos
                    && (!onB || row->reason.find("this Mac cannot open it") != std::string::npos),
                "a name a Mac cannot open or tell: left out, and says so: "
                    + (row == asked.rows.end() ? std::string("no row") : row->reason));
        require(asked.leftOut == 1 && asked.staged, "the other copies are staged");
    }
    std::cout << "case 7b (a name a Mac cannot open on B, or cannot tell on A: that row left out) OK\n";

    // 8. A's libraries holding other tracks in the playlist: OneLibrary
    //    gets one more, the export follows export.pdb and says so.
    {
        std::string extra;
        const std::set<std::string> inPlaylist = [&] {
            std::set<std::string> keys;
            for (const std::string &place : placesInOrder) {
                keys.insert(key(place));
            }
            return keys;
        }();
        for (const auto &catalog : catalogsOfA) {
            if (catalog.format != "onelibrary") {
                continue;
            }
            for (const auto &track : catalog.tracks) {
                if (!track.filePath.empty() && track.playlists.empty()
                    && inPlaylist.count(key(placeOf(track.filePath, a.root))) == 0) {
                    extra = track.filePath;
                    break;
                }
            }
        }
        require(!extra.empty(), "A's OneLibrary has a track in no playlist");
        {
            const PreparedPlaylistExport even = prepare(requestFor(a, b, playlist, probe, tags), b);
            require(std::none_of(even.warnings.begin(), even.warnings.end(),
                                 [](const std::string &one) { return one.find("OneLibrary 5") != std::string::npos; }),
                    "before, OneLibrary holds the playlist's four");
        }
        const auto added = testing::saveChanges(
            {std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), playlist, extra, QString(),
                                                   QStringList{QStringLiteral("onelibrary")})},
            a.pioneerPath(), a.enginePath());
        require(added.error.isEmpty() && added.skippedIds.isEmpty(),
                "A's OneLibrary gets one more track in the playlist: " + added.error.toStdString());

        PlaylistExportRequest uneven = requestFor(a, b, playlist, probe, tags);
        const PreparedPlaylistExport asked = prepare(uneven, b);
        require(asked.refusal.empty(), "the export is not refused");
        const auto warning = std::find_if(asked.warnings.begin(), asked.warnings.end(), [](const std::string &one) {
            return one.find("libraries hold other tracks") != std::string::npos;
        });
        require(warning != asked.warnings.end(), "the overview says A's libraries hold other tracks");
        // A's Engine library has the playlist empty, which is a library
        // holding other tracks too; the count of OneLibrary is what this
        // case changed.
        require(warning->find("OneLibrary 5") != std::string::npos && warning->find("rekordbox 4") != std::string::npos
                    && warning->find("follows rekordbox") != std::string::npos,
                "the warning gives each library's count and the one followed: " + *warning);
        require(asked.rows.size() == placesInOrder.size(), "the export follows the library it names");

        // Picked in OneLibrary, OneLibrary's five go, in its order.
        uneven.sourceFormat = "onelibrary";
        const PreparedPlaylistExport fromOneLibrary = prepare(uneven, b);
        require(fromOneLibrary.refusal.empty(), "picked in OneLibrary: not refused: " + fromOneLibrary.refusal);
        require(fromOneLibrary.rows.size() == placesInOrder.size() + 1
                    && application::normalizedPathKey(fromOneLibrary.rows.back().sourceFile)
                        == application::normalizedPathKey(extra),
                "with the track only OneLibrary has, last");
        require(std::any_of(fromOneLibrary.warnings.begin(), fromOneLibrary.warnings.end(),
                            [](const std::string &one) { return one.find("follows OneLibrary") != std::string::npos; }),
                "and the overview names OneLibrary");
        uneven.sourceFormat = "rekordbox";
        require(prepare(uneven, b).rows.size() == placesInOrder.size(), "picked in rekordbox: rekordbox's four");
        // Engine has the playlist empty: nothing of another library's is
        // exported in its name.
        uneven.sourceFormat = "engine";
        const PreparedPlaylistExport fromEngine = prepare(uneven, b);
        require(fromEngine.rows.empty() && fromEngine.refusal.find("holds no track in Engine DJ") != std::string::npos,
                "picked in Engine DJ, empty there: refused: " + fromEngine.refusal);
        require(fromEngine.refusal.find("rekordbox 4, OneLibrary 5") != std::string::npos,
                "and where its tracks are is said: " + fromEngine.refusal);

        const auto undone = testing::undoSave(added, a.pioneerPath(), a.enginePath());
        require(undone.error.isEmpty(), "Undo on A runs: " + undone.error.toStdString());
        require(databaseBytes(a) == aBytes, "A is as it was");
    }
    std::cout << "case 8 (A's libraries holding other tracks: warned, the export follows one) OK\n";

    // Whether `titles` is a folder (true), a playlist (false) or nothing
    // (none) in each library of a stick, in the order rekordbox,
    // OneLibrary, Engine.
    const auto nodeKinds = [](const testing::EngineChangeStick &stick, const std::vector<std::string> &titles) {
        std::vector<std::optional<bool>> kinds;
        const std::pair<const char *, std::string> libraries[] = {
            {"rekordbox", pathToUtf8(stick.pioneer)}, {"onelibrary", pathToUtf8(stick.pioneer)}, {"engine", stick.engineUtf8()}};
        for (const auto &[format, path] : libraries) {
            const PlaylistPathsRead read = playlistPathsIn(format, path);
            require(read.error.empty(), std::string("the playlists of ") + format + " read");
            std::optional<bool> kind;
            for (const auto &node : read.nodes) {
                if (node.titles == titles) {
                    kind = node.folder;
                }
            }
            kinds.push_back(kind);
        }
        return kinds;
    };
    const std::vector<std::optional<bool>> nowhere{std::nullopt, std::nullopt, std::nullopt};

    // 9. A playlist inside a folder on A, and B without that folder: the
    //    export keeps A's titles, and the save makes the folder in every
    //    library of B, the playlist inside it.
    {
        const std::vector<std::string> titles{"Sets", "Peak"};
        const std::string nested = "Sets/Peak";  // path-ok: a test's own spelling, for the readers' names
        auto made = std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), nested, all, 3);
        made->makeFoldersFrom(titles);
        std::vector<std::shared_ptr<PendingChange>> changes{made};
        for (const std::string &place : seedPlaces) {
            changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), nested,
                                                                    pathToUtf8(a.root / pathFromUtf8(place)), QString(),
                                                                    rekordboxOnes));
        }
        const auto onA = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets Sets/Peak: " + onA.error.toStdString());
        require(nodeKinds(a, {"Sets"}) == std::vector<std::optional<bool>>{true, true, true}, "A has the folder Sets");
        require(nodeKinds(b, {"Sets"}) == nowhere, "B has no Sets");
        const auto bBytes = databaseBytes(b);

        PlaylistExportRequest folded = requestFor(a, b, nested, probe, tags);
        PreparedPlaylistExport asked = prepare(folded, b);
        require(asked.refusal.empty(), "the export is not refused: " + asked.refusal);
        require(!asked.nameNeeded && !asked.playlistExists, "nothing is asked of the name");
        require(asked.targetTitles == titles && asked.targetPlaylist == nested,
                "the target is A's path, folder and all: " + asked.targetPlaylist);
        copyTheUnsure(folded, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.openQuestions == 0 && asked.staged, "the export is staged");
        const auto savedNested = testing::saveChanges(asked.staging.changes, b.pioneerPath(), b.enginePath());
        require(savedNested.error.isEmpty() && savedNested.skippedIds.isEmpty(),
                "the export into a folder saves: " + savedNested.error.toStdString());
        require(nodeKinds(b, {"Sets"}) == std::vector<std::optional<bool>>{true, true, true},
                "B has the folder Sets in every library");
        require(nodeKinds(b, titles) == std::vector<std::optional<bool>>{false, false, false},
                "B has the playlist Peak inside it in every library");
        const Libraries after = readBack(b);
        require(playlistOf(after.rekordbox, nested, b.root) == seedPlaces
                    && playlistOf(after.oneLibrary, nested, b.root) == seedPlaces
                    && playlistOf(after.engine, nested, b.root) == seedPlaces,
                "Peak holds A's tracks in A's order in every library");
        require(playlistOf(after.engine, "Peak", b.root).empty() && playlistOf(after.rekordbox, "Peak", b.root).empty(),
                "no playlist Peak at the top level");
        const auto undone = testing::undoSave(savedNested, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo of the export into a folder runs: " + undone.error.toStdString());
        require(databaseBytes(b) == bBytes, "Undo takes the folder and the playlist away again");

        // B with a playlist Sets where the folder would go: a new name is
        // asked for, and nothing is staged until it is given.
        const auto plain = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Sets", all, 1)}, b.pioneerPath(),
            b.enginePath());
        require(plain.error.isEmpty() && plain.skippedIds.isEmpty(), "B gets a playlist Sets");
        PlaylistExportRequest blocked = requestFor(a, b, nested, probe, tags);
        PreparedPlaylistExport held = prepare(blocked, b);
        require(held.refusal.empty() && held.nameNeeded && !held.staged && held.openQuestions >= 1,
                "a playlist where the folder would go asks for a new name");
        require(held.nameNeededWhy.find("\"Sets\"") != std::string::npos, "and says which: " + held.nameNeededWhy);
        require(held.suggestedName == "Peak", "the name offered is the playlist's own");
        blocked.choices.existing = PlaylistExportChoices::Existing::AddMissing;
        held = prepare(blocked, b);
        require(!held.staged && held.openQuestions >= 1, "adding to it does not answer it");
        blocked.choices.existing = PlaylistExportChoices::Existing::NewName;
        blocked.choices.newName = "Peak";
        held = prepare(blocked, b);
        require(held.staged && held.openQuestions == 0 && held.targetTitles == std::vector<std::string>{"Peak"},
                "a new name answers it, at the top level");
        const auto unplain = testing::undoSave(plain, b.pioneerPath(), b.enginePath());
        require(unplain.error.isEmpty() && databaseBytes(b) == bBytes, "Undo takes B's Sets away again");
    }
    std::cout << "case 9 (a playlist in a folder: B gains the folder in every library; a playlist in its way asks) OK\n";

    // Titles joined by "/", as the readers and Browse spell a playlist.
    const auto spell = [](const std::vector<std::string> &titles) {
        std::string spelled;
        for (const std::string &title : titles) {
            spelled += (spelled.empty() ? "" : "/") + title;
        }
        return spelled;
    };
    // The tracks the one playlist `titles` names holds in each library of
    // a stick, as places among `places` in its order ("?" for another),
    // found by titles and read by ids: the readers' memberships go by the
    // joined path, which two nodes can share. A library with none or two
    // of those titles gives {"none"} or {"twice"}. In the order rekordbox,
    // OneLibrary, Engine.
    const auto membersByTitles = [](const testing::EngineChangeStick &stick, const std::vector<std::string> &titles,
                                    const std::vector<std::string> &places) {
        std::vector<std::vector<std::string>> out;
        const auto count = [](std::size_t n) { return std::vector<std::string>{n == 0 ? "none" : "twice"}; };
        {
            const infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            const auto nodes = playlistNodesByTitles(pdb.playlistTree(), titles);
            if (nodes.size() != 1 || nodes.front().isFolder) {
                out.push_back(count(nodes.size()));
            } else {
                std::map<std::uint32_t, std::string> placeOfId;
                for (const std::string &place : places) {
                    for (const auto id : pdb.trackIdsForFile(pathToUtf8(stick.pioneer), pathToUtf8(stick.root / pathFromUtf8(place)))) {
                        placeOfId[id] = place;
                    }
                }
                std::vector<std::string> held;
                for (const auto id : pdb.playlistTrackIds(nodes.front().id)) {
                    held.push_back(placeOfId.contains(id) ? placeOfId.at(id) : "?");
                }
                out.push_back(held);
            }
        }
        {
            infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer));
            const auto nodes = playlistNodesByTitles(one.playlistTree(), titles);
            if (nodes.size() != 1 || nodes.front().isFolder) {
                out.push_back(count(nodes.size()));
            } else {
                std::map<std::int64_t, std::string> placeOfId;
                for (const std::string &place : places) {
                    try {
                        for (const auto id : one.contentIdsForFile(pathToUtf8(stick.root / pathFromUtf8(place)))) {
                            placeOfId[id] = place;
                        }
                    } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    }
                }
                auto rows = one.playlistContentById(nodes.front().id);
                std::sort(rows.begin(), rows.end(), [](const auto &l, const auto &r) { return l.second < r.second; });
                std::vector<std::string> held;
                for (const auto &[contentId, sequence] : rows) {
                    held.push_back(placeOfId.contains(contentId) ? placeOfId.at(contentId) : "?");
                }
                out.push_back(held);
            }
        }
        {
            const std::string engine = stick.engineUtf8();
            const auto ids = infrastructure::engine::enginePlaylistIdsByTitles(engine, titles);
            if (ids.size() != 1) {
                out.push_back(count(ids.size()));
            } else {
                std::map<std::int64_t, std::string> placeOfId;
                for (const std::string &place : places) {
                    for (const auto id : infrastructure::engine::engineTrackIdsForFile(
                             engine, engine, pathToUtf8(stick.root / pathFromUtf8(place)))) {
                        placeOfId[id] = place;
                    }
                }
                std::vector<std::string> held;
                for (const auto id : infrastructure::engine::engineTrackIdsInPlaylistById(engine, ids.front())) {
                    held.push_back(placeOfId.contains(id) ? placeOfId.at(id) : "?");
                }
                out.push_back(held);
            }
        }
        return out;
    };
    // What membersByTitles found, for a failure's message.
    const auto shown = [](const std::vector<std::vector<std::string>> &held) {
        std::string out;
        for (const auto &library : held) {
            out += " [";
            for (const std::string &place : library) {
                out += place + ";";
            }
            out += "]";
        }
        return out;
    };
    // `titles` made a playlist on a stick, every library, holding `places`
    // (none: empty) in `holding`, through Seabass's own edits by titles:
    // the way a "/" inside a title is written.
    const auto makeByTitles = [&](const testing::EngineChangeStick &stick, const std::vector<std::string> &titles,
                                  const std::vector<std::string> &places, const QStringList &holding) {
        const std::string spelled = spell(titles);  // path-ok: the change's label, the titles go with it
        auto made = std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), spelled, all,
                                                           static_cast<int>(places.size()) + 1);
        made->makeFoldersFrom(titles);
        std::vector<std::shared_ptr<PendingChange>> changes{made};
        for (const std::string &place : places) {
            auto add = std::make_shared<AddToPlaylistChange>(stick.pioneerPath(), stick.enginePath(), spelled,
                                                             pathToUtf8(stick.root / pathFromUtf8(place)), QString(), holding);
            add->findByTitles(titles);
            changes.push_back(add);
        }
        return testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
    };
    // A's playlist `titles`, holding the seed's two, exported to B, which
    // has both tracks already: nothing asked, B gets those very titles.
    const auto exportByTitles = [&](const std::vector<std::string> &titles) {
        const std::string spelled = spell(titles);  // path-ok: the name Browse lists it under
        PlaylistExportRequest request = requestFor(a, b, spelled, probe, tags);
        PreparedPlaylistExport prepared = prepare(request, b);
        require(prepared.refusal.empty(), "the export of \"" + spelled + "\" is not refused: " + prepared.refusal);
        require(prepared.playlistTitles == titles, "A's playlist is found by its titles");
        require(!prepared.nameNeeded && !prepared.playlistExists, "nothing is asked of the name: " + prepared.nameNeededWhy);
        require(prepared.targetTitles == titles && prepared.targetPlaylist == spelled, "the target is A's titles");
        copyTheUnsure(request, prepared, {}, static_cast<int>(seedPlaces.size()), 0);
        require(prepared.openQuestions == 0 && prepared.staged && prepared.toCopy == 0, "the export is staged, nothing to copy");
        return prepared;
    };
    const std::vector<std::vector<std::string>> seedEverywhere{seedPlaces, seedPlaces, seedPlaces};

    // 10. A playlist title holding a "/" on A: B gets that very title, in
    //     every library, read back by titles; no folder is made of it.
    {
        const std::vector<std::string> titles{"Seed/Check"};  // path-ok: one title
        const auto onA = makeByTitles(a, titles, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        require(nodeKinds(a, titles) == std::vector<std::optional<bool>>{false, false, false},
                "A has one playlist of that title in every library");
        const auto onAHeld = membersByTitles(a, titles, seedPlaces);
        require(onAHeld[0] == seedPlaces && onAHeld[1] == seedPlaces,
                "A's playlist holds the seed's two in both rekordbox libraries:" + shown(onAHeld));
        const auto bBytes = databaseBytes(b);
        const PreparedPlaylistExport prepared = exportByTitles(titles);
        const auto saved = testing::saveChanges(prepared.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "the export saves: " + saved.error.toStdString());
        require(nodeKinds(b, titles) == std::vector<std::optional<bool>>{false, false, false},
                "B has the playlist of that very title in every library");
        require(nodeKinds(b, {"Seed"}) == nowhere, "no folder is made of the \"/\"");
        require(membersByTitles(b, titles, seedPlaces) == seedEverywhere,
                "it holds A's tracks in A's order in every library:" + shown(membersByTitles(b, titles, seedPlaces)));
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty() && databaseBytes(b) == bBytes, "Undo takes it away again");
    }
    std::cout << "case 10 (a playlist title holding a \"/\": B gets that title in every library) OK\n";

    // 11. A folder title holding a "/" on A: B gets that folder, the
    //     playlist inside it, in every library.
    {
        const std::vector<std::string> titles{"Old/New", "Peak"};  // path-ok: a folder's one title
        const auto onA = makeByTitles(a, titles, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the folder and playlist: " + onA.error.toStdString());
        require(nodeKinds(a, {"Old/New"}) == std::vector<std::optional<bool>>{true, true, true},  // path-ok: one title
                "A has the folder in every library");
        const auto bBytes = databaseBytes(b);
        const PreparedPlaylistExport prepared = exportByTitles(titles);
        const auto saved = testing::saveChanges(prepared.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "the export saves: " + saved.error.toStdString());
        require(nodeKinds(b, {"Old/New"}) == std::vector<std::optional<bool>>{true, true, true},  // path-ok: one title
                "B has the folder of that very title in every library");
        require(nodeKinds(b, titles) == std::vector<std::optional<bool>>{false, false, false},
                "and the playlist inside it");
        require(nodeKinds(b, {"Old"}) == nowhere, "no folder is made of the \"/\"");
        require(membersByTitles(b, titles, seedPlaces) == seedEverywhere,
                "it holds A's tracks in A's order in every library:" + shown(membersByTitles(b, titles, seedPlaces)));
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty() && databaseBytes(b) == bBytes, "Undo takes them away again");
    }
    std::cout << "case 11 (a folder title holding a \"/\": B gets that folder in every library) OK\n";

    // 12. A playlist "AC/DC" on A, and B with a folder AC holding a
    //     playlist DC: both read "AC/DC", and stay two things. B's DC is
    //     not taken for the export's playlist, and keeps what it held.
    {
        const std::vector<std::string> one{"AC/DC"};  // path-ok: one title
        const std::vector<std::string> two{"AC", "DC"};
        const auto onA = makeByTitles(a, one, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        const auto onB = makeByTitles(b, two, {seedPlaces.front()}, all);
        require(onB.error.isEmpty() && onB.skippedIds.isEmpty(), "B gets the folder and its playlist: " + onB.error.toStdString());
        const std::vector<std::vector<std::string>> bOwn(3, std::vector<std::string>{seedPlaces.front()});
        require(membersByTitles(b, two, seedPlaces) == bOwn, "B's DC holds its one track:" + shown(membersByTitles(b, two, seedPlaces)));
        const auto bBytes = databaseBytes(b);
        const PreparedPlaylistExport prepared = exportByTitles(one);
        require(std::any_of(prepared.warnings.begin(), prepared.warnings.end(),
                            [](const std::string &w) {
                                return w.find("already has a playlist or folder that reads \"AC/DC\"") != std::string::npos;
                            }),
                "the overview says B already has something that reads AC/DC");
        const auto saved = testing::saveChanges(prepared.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "the export saves: " + saved.error.toStdString());
        require(nodeKinds(b, one) == std::vector<std::optional<bool>>{false, false, false},
                "B has the playlist AC/DC at the top level in every library");
        require(nodeKinds(b, {"AC"}) == std::vector<std::optional<bool>>{true, true, true}, "and still the folder AC");
        require(membersByTitles(b, one, seedPlaces) == seedEverywhere,
                "AC/DC holds A's tracks in A's order:" + shown(membersByTitles(b, one, seedPlaces)));
        require(membersByTitles(b, two, seedPlaces) == bOwn,
                "B's DC holds what it held, nothing added:" + shown(membersByTitles(b, two, seedPlaces)));
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty() && databaseBytes(b) == bBytes, "Undo takes AC/DC away again");
    }
    std::cout << "case 12 (a playlist AC/DC and a folder AC holding DC: two things on B) OK\n";

    // Whether one of an overview's lines holds `text`.
    const auto warned = [](const PreparedPlaylistExport &prepared, const std::string &text) {
        return std::any_of(prepared.warnings.begin(), prepared.warnings.end(),
                           [&](const std::string &w) { return w.find(text) != std::string::npos; });
    };

    // 13. A title holding a ";" on A, in its rekordbox libraries, and B
    //     with an Engine library, which takes no ";": a new name is asked
    //     for on the page, not refused by the save. A new name holding
    //     one leaves it open; one without answers it.
    {
        const std::string semi = "Semi;colon";
        std::vector<std::shared_ptr<PendingChange>> changes{
            std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), semi, rekordboxOnes,
                                                   static_cast<int>(seedPlaces.size()) + 1)};
        for (const std::string &place : seedPlaces) {
            changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), semi,
                                                                    pathToUtf8(a.root / pathFromUtf8(place)), QString(),
                                                                    rekordboxOnes));
        }
        const auto onA = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        PlaylistExportRequest request = requestFor(a, b, semi, probe, tags);
        PreparedPlaylistExport asked = prepare(request, b);
        require(asked.refusal.empty() && asked.nameNeeded && !asked.staged && asked.openQuestions >= 1,
                "a \";\" with Engine on B asks for a new name: " + asked.refusal);
        require(asked.nameNeededWhy.find("\";\"") != std::string::npos, "and says why: " + asked.nameNeededWhy);
        const std::string suggested = asked.suggestedName;
        require(suggested == "Semi, colon", "the name offered has no \";\": " + suggested);
        require(asked.newNameRefused.empty(), "no new name given, none refused");
        {
            // B without an Engine library: a ";" asks nothing there. The
            // Engine library is moved aside for the question and put back;
            // nothing is saved meanwhile.
            const fs::path away = b.root / "Engine Library away";
            fs::rename(b.engine, away);
            PlaylistExportRequest noEngine = request;
            noEngine.targetEnginePath.clear();
            PreparedPlaylistExport plain = prepare(noEngine, b);
            require(plain.refusal.empty() && !plain.nameNeeded && plain.targetTitles == std::vector<std::string>{semi},
                    "without Engine on B the title goes as it is: " + plain.refusal + plain.nameNeededWhy);
            copyTheUnsure(noEngine, plain, {}, static_cast<int>(seedPlaces.size()), 0);
            require(plain.staged && plain.openQuestions == 0, "and it is staged");
            fs::rename(away, b.engine);
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        }
        request.choices.existing = PlaylistExportChoices::Existing::NewName;
        request.choices.newName = "Semi;other";
        asked = prepare(request, b);
        require(!asked.staged && asked.openQuestions >= 1, "a new name holding a \";\" does not answer it");
        require(asked.newNameRefused == "Engine DJ takes no \";\" in a name. Pick a name without one.",
                "and the page says why: " + asked.newNameRefused);
        request.choices.newName = seed;
        asked = prepare(request, b);
        require(!asked.staged && asked.openQuestions >= 1
                    && asked.newNameRefused == "The other stick already has a playlist or folder of that name. Pick another.",
                "a name B has already is refused, and says so: " + asked.newNameRefused);
        request.choices.newName = suggested;
        asked = prepare(request, b);
        require(asked.newNameRefused.empty(), "the name offered is not refused: " + asked.newNameRefused);
        copyTheUnsure(request, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged && asked.openQuestions == 0 && asked.targetTitles == std::vector<std::string>{suggested},
                "the name offered answers it");
        const auto saved = testing::saveChanges(asked.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "and it saves: " + saved.error.toStdString());
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo runs: " + undone.error.toStdString());
    }
    std::cout << "case 13 (a \";\" in a title with Engine on B: a new name asked for on the page) OK\n";

    // 13b. Names that look the same (#512). B has "Café" with its accent
    //      stored another way, as a Mac often stores it: A's "Café" is that
    //      playlist, asked about as one of the same spelling is, and its
    //      missing tracks go into B's own. A new name that is B's with its
    //      accents stored otherwise is refused. B's "House" beside A's
    //      "house" is another playlist: made, and the overview says so.
    {
        const std::string composed = "Caf\u00e9";
        const std::string decomposed = "Cafe\u0301";
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const std::string &name : {composed, std::string("house")}) {
            changes.push_back(std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), name, rekordboxOnes,
                                                                     static_cast<int>(seedPlaces.size()) + 1));
            for (const std::string &place : seedPlaces) {
                changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), name,
                                                                        pathToUtf8(a.root / pathFromUtf8(place)),
                                                                        QString(), rekordboxOnes));
            }
        }
        const auto onA = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlists: " + onA.error.toStdString());
        const auto onB = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), decomposed, all),
             std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "House", all)},
            b.pioneerPath(), b.enginePath());
        require(onB.error.isEmpty() && onB.skippedIds.isEmpty(), "B gets its playlists: " + onB.error.toStdString());

        PlaylistExportRequest lower = requestFor(a, b, "house", probe, tags);
        PreparedPlaylistExport asked = prepare(lower, b);
        require(asked.refusal.empty() && !asked.playlistExists && !asked.nameNeeded,
                "B's \"House\" is another playlist: nothing asked");
        copyTheUnsure(lower, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged, "the export is staged");
        require(warned(asked, "\"House\"") && warned(asked, "only the capitals differ"),
                "and the overview says B has one differing only in capitals");

        PlaylistExportRequest request = requestFor(a, b, composed, probe, tags);
        asked = prepare(request, b);
        std::cout << "  13b accent: exists " << asked.playlistExists << ", target " << asked.targetPlaylist
                  << (asked.targetPlaylist == decomposed ? " (B's spelling)" : " (A's spelling)") << "\n";
        require(asked.refusal.empty() && asked.playlistExists && !asked.staged && asked.openQuestions >= 1,
                "B's playlist of the same name, its accent stored another way, is asked about: " + asked.refusal);
        require(asked.targetTitles == std::vector<std::string>{decomposed}, "and found by B's own spelling");
        request.choices.existing = PlaylistExportChoices::Existing::NewName;
        request.choices.newName = composed;
        asked = prepare(request, b);
        require(!asked.staged && asked.newNameRefused.find("accents stored another way") != std::string::npos,
                "a new name that is B's with its accents stored otherwise is refused: " + asked.newNameRefused);
        request.choices.existing = PlaylistExportChoices::Existing::AddMissing;
        request.choices.newName.clear();
        asked = prepare(request, b);
        copyTheUnsure(request, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged && asked.openQuestions == 0, "adding the missing ones answers it");
        const auto saved = testing::saveChanges(asked.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "and it saves: " + saved.error.toStdString());
        const Libraries after = readBack(b);
        require(playlistOf(after.rekordbox, composed, b.root).empty() && playlistOf(after.engine, composed, b.root).empty(),
                "no second \"Caf\u00e9\" on B");
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo runs: " + undone.error.toStdString());

        const auto undoneB = testing::undoSave(onB, b.pioneerPath(), b.enginePath());
        require(undoneB.error.isEmpty(), "Undo of B's playlists runs: " + undoneB.error.toStdString());
        const auto undoneA = testing::undoSave(onA, a.pioneerPath(), a.enginePath());
        require(undoneA.error.isEmpty(), "Undo of A's playlists runs: " + undoneA.error.toStdString());
    }
    std::cout << "case 13b (names that look the same: B's own spelling of an accent, capitals said) OK\n";

    // 13c. A folder B has with its accent stored another way (#512): A's
    //      "Café Folder/New" goes into B's own folder, under B's spelling,
    //      and no second folder that looks the same is made. With that
    //      folder spelled two ways on B a new name is asked for. A folder
    //      that differs only in capitals is another one: made, and said.
    {
        const std::string composed = "Caf\u00e9 Folder";
        const std::string decomposed = "Cafe\u0301 Folder";
        const std::vector<std::string> titles{composed, "New"};
        const auto onA = makeByTitles(a, titles, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        const auto onB = testing::saveChanges(
            {std::make_shared<CreateFolderChange>(b.pioneerPath(), b.enginePath(), decomposed, rekordboxOnes)},
            b.pioneerPath(), b.enginePath());
        require(onB.error.isEmpty() && onB.skippedIds.isEmpty(), "B gets its folder: " + onB.error.toStdString());
        PlaylistExportRequest request = requestFor(a, b, spell(titles), probe, tags);
        PreparedPlaylistExport prepared = prepare(request, b);
        std::cout << "  13c accent: target " << spell(prepared.targetTitles)
                  << (prepared.targetTitles.front() == decomposed ? " (B's spelling)" : " (A's spelling)") << "\n";
        require(prepared.refusal.empty() && !prepared.nameNeeded && !prepared.playlistExists,
                "nothing asked: " + prepared.refusal + prepared.nameNeededWhy);
        require(prepared.targetTitles == std::vector<std::string>{decomposed, "New"},
                "the playlist goes into B's own folder, by B's spelling");
        copyTheUnsure(request, prepared, {}, static_cast<int>(seedPlaces.size()), 0);
        require(prepared.openQuestions == 0 && prepared.staged, "the export is staged");
        const auto saved = testing::saveChanges(prepared.staging.changes, b.pioneerPath(), b.enginePath());
        require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "the export saves: " + saved.error.toStdString());
        require(nodeKinds(b, {composed}) == nowhere, "no second folder that looks the same on B");
        require(nodeKinds(b, {decomposed, "New"}) == std::vector<std::optional<bool>>{false, false, false},
                "the playlist in B's folder in every library");
        const auto undone = testing::undoSave(saved, b.pioneerPath(), b.enginePath());
        require(undone.error.isEmpty(), "Undo runs: " + undone.error.toStdString());

        const auto twice = testing::saveChanges(
            {std::make_shared<CreateFolderChange>(b.pioneerPath(), b.enginePath(), composed, rekordboxOnes)},
            b.pioneerPath(), b.enginePath());
        require(twice.error.isEmpty(), "B gets the folder in A's spelling too: " + twice.error.toStdString());
        prepared = prepare(request, b);
        require(prepared.refusal.empty() && prepared.nameNeeded
                    && prepared.nameNeededWhy.find("more than one way") != std::string::npos
                    && prepared.nameNeededWhy.find("at the top level") != std::string::npos
                    && prepared.nameNeededWhy.find("rename the folder in Browse") != std::string::npos,
                "spelled two ways on B, a new name is asked for, where it lands and the other way said: "
                    + prepared.nameNeededWhy);
        require(testing::undoSave(twice, b.pioneerPath(), b.enginePath()).error.isEmpty(), "Undo runs");

        const std::vector<std::string> lower{"house folder", "New"};
        const auto onALower = makeByTitles(a, lower, seedPlaces, rekordboxOnes);
        require(onALower.error.isEmpty(), "A gets the lower case one: " + onALower.error.toStdString());
        const auto onBUpper = testing::saveChanges(
            {std::make_shared<CreateFolderChange>(b.pioneerPath(), b.enginePath(), "House Folder", rekordboxOnes)},
            b.pioneerPath(), b.enginePath());
        require(onBUpper.error.isEmpty(), "B gets \"House Folder\": " + onBUpper.error.toStdString());
        PlaylistExportRequest lowerRequest = requestFor(a, b, spell(lower), probe, tags);
        prepared = prepare(lowerRequest, b);
        require(prepared.refusal.empty() && !prepared.nameNeeded && prepared.targetTitles == lower,
                "B's \"House Folder\" is another folder: " + prepared.refusal + prepared.nameNeededWhy);
        copyTheUnsure(lowerRequest, prepared, {}, static_cast<int>(seedPlaces.size()), 0);
        require(warned(prepared, "\"House Folder\"") && warned(prepared, "only the capitals differ"),
                "and the overview says B has a folder differing only in capitals");
        for (const SaveLoopResult *made : {&onBUpper, &onALower, &onB, &onA}) {
            const testing::EngineChangeStick &on = (made == &onBUpper || made == &onB) ? b : a;
            require(testing::undoSave(*made, on.pioneerPath(), on.enginePath()).error.isEmpty(), "Undo runs");
        }
    }
    std::cout << "case 13c (a folder B has with its accent stored another way: B's own, capitals said) OK\n";

    // 14. A playlist in a folder "Twice" on A, and B's OneLibrary with two
    //     folders "Twice" at the top level (rekordbox allows it; Seabass's
    //     writers never make one): the save would have no folder to pick,
    //     so the page asks for a new name. Then a new name that B already
    //     reads otherwise ("AC/DC", case 12's folder AC holding DC) is
    //     made, with a line in the overview.
    {
        const std::vector<std::string> titles{"Twice", "Peak"};
        const auto onA = makeByTitles(a, titles, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets Twice/Peak: " + onA.error.toStdString());
        {
            const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(b.pioneer));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
            for (int i = 0; i < 2; ++i) {
                conn.exec("INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                          "SELECT max(playlist_id) + 1, (SELECT count(*) FROM playlist WHERE playlist_id_parent = 0), "
                          "'Twice', NULL, 1, 0 FROM playlist");
            }
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        PlaylistExportRequest request = requestFor(a, b, spell(titles), probe, tags);  // path-ok: Browse's name
        PreparedPlaylistExport asked = prepare(request, b);
        require(asked.refusal.empty() && asked.nameNeeded && !asked.staged && asked.openQuestions >= 1,
                "two folders where one would go ask for a new name: " + asked.refusal);
        require(asked.nameNeededWhy.find("\"Twice\" more than once") != std::string::npos,
                "and say which: " + asked.nameNeededWhy);
        request.choices.existing = PlaylistExportChoices::Existing::NewName;
        request.choices.newName = "AC/DC";  // path-ok: one title
        asked = prepare(request, b);
        copyTheUnsure(request, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged && asked.openQuestions == 0, "a new name answers it");
        require(warned(asked, "already has a playlist or folder that reads \"AC/DC\""),
                "the overview says B already reads AC/DC otherwise");
    }
    std::cout << "case 14 (two folders where one would go: asked on the page; a new name B reads otherwise: said) OK\n";

    // 15. A playlist "Mix/Up" on A; B has it in its rekordbox libraries
    //     only, and in Engine a folder Mix holding Up, which reads the
    //     same. Adding the missing tracks makes the playlist in Engine
    //     beside that folder: the overview says so.
    {
        const std::vector<std::string> one{"Mix/Up"};  // path-ok: one title
        const auto onA = makeByTitles(a, one, seedPlaces, rekordboxOnes);
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        auto rekordboxPlaylist = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), spell(one),
                                                                        rekordboxOnes, 1);
        rekordboxPlaylist->makeFoldersFrom(one);
        auto engineFolder = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Mix/Up",  // path-ok: a label
                                                                   QStringList{QStringLiteral("engine")}, 1);
        engineFolder->makeFoldersFrom({"Mix", "Up"});
        const auto onB = testing::saveChanges({rekordboxPlaylist, engineFolder}, b.pioneerPath(), b.enginePath());
        require(onB.error.isEmpty() && onB.skippedIds.isEmpty(), "B gets both: " + onB.error.toStdString());
        PlaylistExportRequest request = requestFor(a, b, spell(one), probe, tags);  // path-ok: Browse's name
        PreparedPlaylistExport asked = prepare(request, b);
        require(asked.refusal.empty() && asked.playlistExists && !asked.staged, "B's playlist is asked about: " + asked.refusal);
        request.choices.existing = PlaylistExportChoices::Existing::AddMissing;
        asked = prepare(request, b);
        require(asked.refusal.empty(), "adding is not refused: " + asked.refusal);
        copyTheUnsure(request, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged && asked.openQuestions == 0, "adding the missing tracks is staged");
        require(warned(asked, "already has a playlist or folder that reads \"Mix/Up\""),  // path-ok: one title
                "the overview says B already reads Mix/Up otherwise");
    }
    std::cout << "case 15 (added to where it is missing, beside a node that reads the same: said) OK\n";

    // 16. A playlist "Semi;colon" in a folder "Lid" on A, and B with a
    //     playlist "Lid" where the folder would go: that question asks
    //     first, and with Engine on B the name offered has no ";" either.
    {
        const std::vector<std::string> titles{"Lid", "Semi;colon"};
        // A's rekordbox libraries only: its Engine library takes no ";".
        const std::string label = spell(titles);  // path-ok: the change's label, the titles go with it
        auto made = std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), label, rekordboxOnes,
                                                           static_cast<int>(seedPlaces.size()) + 1);
        made->makeFoldersFrom(titles);
        std::vector<std::shared_ptr<PendingChange>> changes{made};
        for (const std::string &place : seedPlaces) {
            auto add = std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), label,
                                                             pathToUtf8(a.root / pathFromUtf8(place)), QString(),
                                                             rekordboxOnes);
            add->findByTitles(titles);
            changes.push_back(add);
        }
        const auto onA = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(onA.error.isEmpty() && onA.skippedIds.isEmpty(), "A gets the playlist: " + onA.error.toStdString());
        const auto onB = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Lid", rekordboxOnes, 1)},
            b.pioneerPath(), b.enginePath());
        require(onB.error.isEmpty() && onB.skippedIds.isEmpty(), "B gets the playlist Lid: " + onB.error.toStdString());
        PlaylistExportRequest request = requestFor(a, b, spell(titles), probe, tags);  // path-ok: Browse's name
        PreparedPlaylistExport asked = prepare(request, b);
        require(asked.refusal.empty() && asked.nameNeeded && !asked.staged, "a new name is asked for: " + asked.refusal);
        require(asked.nameNeededWhy.find("playlist \"Lid\" where a folder") != std::string::npos,
                "by the folder question: " + asked.nameNeededWhy);
        require(asked.suggestedName == "Semi, colon", "the name offered has no \";\": " + asked.suggestedName);
        request.choices.existing = PlaylistExportChoices::Existing::NewName;
        request.choices.newName = asked.suggestedName;
        asked = prepare(request, b);
        require(asked.newNameRefused.empty(), "the name offered is not refused: " + asked.newNameRefused);
        copyTheUnsure(request, asked, {}, static_cast<int>(seedPlaces.size()), 0);
        require(asked.staged && asked.openQuestions == 0, "and it answers the question");
    }
    std::cout << "case 16 (a \";\" title asked about by the folder question: the name offered has none) OK\n";

    // 17. B's catalogs read, then its playlists unreadable in Engine: the
    //     export is refused, the library named as the page names it. The
    //     catalogs come from the cache (warmed by a first prepare); m.db
    //     then gives way to a folder of the same mtime, so only the
    //     playlist read meets it. The cache's stamp also reads the file's
    //     size and head (#422), which a folder cannot keep, so this block's
    //     cache answers m.db's first stamp throughout. Put back after.
    {
        const fs::path db = b.engine / "Database2" / "m.db";
        const fs::path away = b.engine / "Database2" / "m.db away";
        std::optional<LibraryCatalogCache::CatalogStamp> pinnedEngine;
        LibraryCatalogCache pinning(
            LibraryCatalogCache::realStageForTesting(),
            [&, real = LibraryCatalogCache::realMtimeForTesting()](const std::string &format,
                                                                   const std::string &path) {
                if (format != "engine"
                    || LibraryCatalogCache::catalogFile(format, path).lexically_normal() != db.lexically_normal()) {
                    return real(format, path);
                }
                if (!pinnedEngine) {
                    pinnedEngine = real(format, path);
                }
                return *pinnedEngine;
            });
        LibraryCatalogCache::setInstanceForTesting(&pinning);
        const auto unpin = qScopeGuard([] { LibraryCatalogCache::setInstanceForTesting(nullptr); });
        PlaylistExportRequest request = requestFor(a, b, seed, probe, tags);
        PreparedPlaylistExport warm = prepare(request, b);
        require(warm.refusal.empty(), "B reads at first: " + warm.refusal);
        require(pinnedEngine.has_value(), "B's Engine catalog came through this block's cache");
        const fs::file_time_type stamp = fs::last_write_time(db);
        fs::rename(db, away);
        // m.db put back however this block is left.
        const auto putBack = qScopeGuard([&] {
            std::error_code ec;
            fs::remove(db, ec);
            fs::rename(away, db, ec);
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        });
        fs::create_directory(db);
        fs::last_write_time(db, stamp);
        const PreparedPlaylistExport unread = preparePlaylistExport(request, application::CancellationToken::none());
        require(unread.refusal
                    == "The other stick's playlists could not be read in Engine DJ, so nothing is exported. Check the "
                       "stick and try again.",
                "refused, Engine named as the page names it: " + unread.refusal);
    }
    std::cout << "case 17 (B's playlists unreadable after its catalogs read: refused, the library named) OK\n";

    // 18. A's libraries written while the export is prepared, after they
    //     were read (a restore of A landing then, #342): the fields read
    //     may not belong to the files noted for the save, so the export is
    //     refused and nothing staged. Put back after.
    {
        // B has the playlist by now: a new name, so the export gets as far
        // as staging.
        PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
        request.choices.existing = PlaylistExportChoices::Existing::NewName;
        request.choices.newName = "Export While Written";
        const fs::path pdb = a.pioneer / "rekordbox" / "export.pdb";
        const fs::file_time_type stamp = fs::last_write_time(pdb);
        const auto putBack = qScopeGuard([&] {
            std::error_code ec;
            fs::last_write_time(pdb, stamp, ec);
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        });
        // Every question answered first, so it gets as far as staging.
        {
            const PreparedPlaylistExport asked = prepare(request, b);
            for (const auto &row : asked.rows) {
                if (row.status == PlaylistExportRow::Status::Unsure) {
                    request.choices.unsure[row.sourceFile] = "copy";
                } else if (row.status == PlaylistExportRow::Status::Differs) {
                    request.choices.differing[row.sourceFile] = false;
                }
            }
        }
        request.afterSourceReadForTesting = [&] { fs::last_write_time(pdb, stamp + std::chrono::seconds(10)); };
        const PreparedPlaylistExport changed = prepare(request, b);
        const std::string expected = "This stick's libraries changed while the export was prepared (a restore or "
                                     "another program wrote them), so what was read of its tracks may not match "
                                     "their files now. Nothing is staged. Export the playlist again.";
        require(changed.refusal == expected, "refused, saying why: " + changed.refusal);
        require(!changed.staged && changed.staging.changes.empty(), "nothing is staged");
        // Without the write, the same request stages.
        request.afterSourceReadForTesting = nullptr;
        const PreparedPlaylistExport unchanged = prepare(request, b);
        require(unchanged.refusal.empty() && unchanged.staged, "unwritten, it stages: " + unchanged.refusal);
    }
    std::cout << "case 18 (A's libraries written while the export is prepared: refused, nothing staged) OK\n";

    // The export of `playlist` to B, which has none of its tracks, as a new
    // playlist `name`, or into the one B has: prepared and staged, to be
    // saved after A has changed (#371).
    // `afterRead`: called in the last run, once A's libraries are read.
    const auto staged = [&](bool intoTheOneThere = false, const std::function<void()> &afterRead = nullptr) {
        PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
        request.choices.existing = intoTheOneThere ? PlaylistExportChoices::Existing::AddMissing
                                                   : PlaylistExportChoices::Existing::Ask;
        PreparedPlaylistExport ready = prepare(request, b);
        for (const auto &row : ready.rows) {
            if (row.status == PlaylistExportRow::Status::Unsure) {
                request.choices.unsure[row.sourceFile] = "copy";
            }
        }
        request.afterSourceReadForTesting = afterRead;
        ready = prepare(request, b);
        require(ready.refusal.empty() && ready.staged, "the export is staged: " + ready.refusal);
        return ready;
    };
    const auto saveOnB = [&](const PreparedPlaylistExport &ready) {
        return testing::saveChanges(ready.staging.changes, b.pioneerPath(), b.enginePath());
    };
    const auto fileOnA = [&](const std::string &place) { return pathToUtf8(a.root / pathFromUtf8(place)); };
    const auto commentOnA = [&](const std::string &place, const std::string &text) {
        const auto done = testing::saveChanges(
            {std::make_shared<TrackFieldEditChange>(a.pioneerPath(), a.enginePath(), fileOnA(place), "T",
                                                    TrackFieldValue{TrackField::Comment, std::nullopt, text},
                                                    findTrackRows(a.pioneerPath(), a.enginePath(), fileOnA(place)))},
            a.pioneerPath(), a.enginePath());
        require(done.error.isEmpty() && done.skippedIds.isEmpty(), "A's comment is edited: " + done.error.toStdString());
    };
    const auto cueOnA = [&](const std::string &place, double at, int slot) {
        const domain::Track row = *byPlace(readBack(a).rekordbox, a.root).at(key(place)).front();
        const auto done = testing::saveChanges(
            {std::make_shared<AddCueChange>(QStringLiteral("rekordbox"), a.pioneerPath(), QString::fromStdString(row.sourceId),
                                            at, QStringLiteral("hot"), slot, QStringLiteral("#FF0000"), QString(), false, 0.0,
                                            QStringLiteral("T"))},
            a.pioneerPath(), a.enginePath());
        require(done.error.isEmpty() && done.skippedIds.isEmpty(), "A's track gets a cue: " + done.error.toStdString());
    };
    const auto putBack = [](const fs::path &file, const std::string &bytes) {
        const fs::path beside = file.parent_path() / "put-back";
        std::ofstream(beside, std::ios::binary) << bytes;
        fs::rename(beside, file);
    };
    // A cue in the track's analysis file alone, as a player writes one: the
    // databases stay byte for byte as they were.
    const auto cueInAnalysisOnA = [&](const std::string &place, double at, int slot) {
        const auto was = databaseBytes(a);
        cueOnA(place, at, slot);
        putBack(a.pioneer / "rekordbox" / "export.pdb", was.at("export.pdb"));
        putBack(pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(a.pioneer))),
                was.at("exportLibrary.db"));
        require(databaseBytes(a) == was, "A's databases are as they were");
    };
    // B's three rows of the track against A's export.pdb row now.
    const auto expectAsOnA = [&](const std::string &place, const std::string &when) {
        const domain::Track onA = *byPlace(readBack(a).rekordbox, a.root).at(key(place)).front();
        const Libraries now = readBack(b);
        for (const auto &[tracks, library] : {std::pair{&now.rekordbox, "export.pdb"}, std::pair{&now.oneLibrary, "OneLibrary"},
                                              std::pair{&now.engine, "Engine DJ"}}) {
            const auto rows = byPlace(*tracks, b.root);
            const auto row = rows.find(key(place));
            expect(row != rows.end() && row->second.size() == 1, when + ": B lists the track in " + library);
            if (row == rows.end()) {
                continue;
            }
            const domain::Track &onB = *row->second.front();
            expect(onB.comment == onA.comment, when + ": " + library + " has A's comment \"" + onA.comment + "\", not \""
                                                   + onB.comment + "\"");
            const auto atA = cuePositions(onA);
            const auto atB = cuePositions(onB);
            bool same = atA.size() == atB.size();
            for (std::size_t i = 0; same && i < atA.size(); ++i) {
                same = std::fabs(atA[i] - atB[i]) < 1.0;
            }
            expect(same, when + ": " + library + " has A's cues (" + std::to_string(atA.size()) + " against "
                             + std::to_string(atB.size()) + ")");
        }
    };
    const auto expectPlaylistOnB = [&](const std::string &name, const std::vector<std::string> &places, const std::string &when) {
        const Libraries now = readBack(b);
        expect(playlistOf(now.rekordbox, name, b.root) == places && playlistOf(now.oneLibrary, name, b.root) == places
                   && playlistOf(now.engine, name, b.root) == places,
               when + ": the playlist on B holds what is expected, in order");
    };
    // How often A was read past the cache: a second read drops A's catalogs
    // from it first, once for each read.
    const auto readsAgain = [&] {
        return LibraryCatalogCache::instance().invalidationCount("rekordbox", pathToUtf8(a.pioneer));
    };
    const std::vector<std::string> inOrder = placesInOrder;
    const auto without = [&](const std::string &gone) {
        std::vector<std::string> left = inOrder;
        left.erase(std::remove(left.begin(), left.end(), gone), left.end());
        return left;
    };
    const std::string first = inOrder.front();
    const std::string second = inOrder[1];

    // 19. A edited between the export's staging and the save: cues, fields
    //     and analysis of a copy are all those A has at the save.
    {
        bareAgain();
        commentOnA(first, "before");
        const PreparedPlaylistExport ready = staged();
        commentOnA(first, "after");
        cueOnA(first, 4321.0, 7);
        const auto readsBefore = readsAgain();
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "19: it saves: " + done.error.toStdString());
        expect(readsAgain() == readsBefore + 1, "19: A is read once more for the whole save, not once a track");
        expectAsOnA(first, "19");
        expectAsOnA(second, "19");
        expectPlaylistOnB(playlist, inOrder, "19");
    }
    std::cout << "case 19 (A edited after staging: all of a track from the save's moment) done\n";

    // 20. A as it was, or its files only touched: nothing is read again.
    {
        bareAgain();
        const PreparedPlaylistExport ready = staged();
        const fs::path pdb = a.pioneer / "rekordbox" / "export.pdb";
        fs::last_write_time(pdb, fs::last_write_time(pdb) + std::chrono::seconds(10));
        const auto readsBefore = readsAgain();
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "20: it saves: " + done.error.toStdString());
        expect(readsAgain() == readsBefore, "20: A unchanged is not read again");
        expectAsOnA(first, "20");
        expectPlaylistOnB(playlist, inOrder, "20");
    }
    std::cout << "case 20 (A unchanged: no second read) done\n";

    // 21. An edit of A that leaves every file's size and time as they were.
    {
        bareAgain();
        commentOnA(first, "same length 1");
        const PreparedPlaylistExport ready = staged();
        std::map<fs::path, std::pair<std::uintmax_t, fs::file_time_type>> were;
        for (const fs::path &dir : {a.pioneer / "rekordbox", a.engine / "Database2"}) {
            for (const auto &entry : fs::directory_iterator(dir)) {
                if (entry.is_regular_file()) {
                    were[entry.path()] = {entry.file_size(), entry.last_write_time()};
                }
            }
        }
        commentOnA(first, "same length 2");
        for (const auto &[file, was] : were) {
            if (fs::exists(file)) {
                expect(fs::file_size(file) == was.first, "21: " + pathToUtf8(file.filename()) + " keeps its size");
                fs::last_write_time(file, was.second);
            }
        }
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "21: it saves: " + done.error.toStdString());
        expectAsOnA(first, "21");
        // What a page reads of A after it, from the cache as it is: every
        // library of the one moment, none kept from before.
        const StickCatalogRead cached =
            readAllStickCatalogTracks(pathToUtf8(a.pioneer), application::CancellationToken::none());
        for (const auto *library : {&cached.catalogs.rekordbox, &cached.catalogs.oneLibrary, &cached.catalogs.engine}) {
            expect(library->has_value(), "21: A reads");
            const auto rows = byPlace(library->value(), a.root);
            const auto row = rows.find(key(first));
            expect(row == rows.end() || row->second.front()->comment == "same length 2",
                   "21: A's cached rows are of the save's moment");
        }
    }
    std::cout << "case 21 (an edit of A with sizes and times kept: seen) done\n";

    // 22. Only an analysis file of A changed, as a player writes cues into
    //     it: the databases are byte for byte as they were.
    {
        bareAgain();
        const PreparedPlaylistExport ready = staged();
        cueInAnalysisOnA(second, 8765.0, 6);
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "22: it saves: " + done.error.toStdString());
        expectAsOnA(second, "22");
    }
    std::cout << "case 22 (cues changed in A's analysis file alone: seen) done\n";

    const auto notesName = [](const SaveLoopResult &done, const QString &what) {
        return done.notes.size() == 1 && done.notes.front().contains(what)
               && done.notes.front().contains(QStringLiteral("was not exported"));
    };
    // The rows of a track on A deleted there, with the playlists that hold
    // it, and put back.
    const auto deleteOnA = [&](const std::set<std::string> &places) {
        std::set<std::vector<std::string>> holding;
        const Libraries now = readBack(a);
        for (const auto *tracks : {&now.rekordbox, &now.oneLibrary, &now.engine}) {
            for (const auto &track : *tracks) {
                if (!track.filePath.empty() && places.count(placeOf(track.filePath, a.root))) {
                    for (const auto &held : track.playlists) {
                        holding.insert(held.titles.empty() ? std::vector<std::string>{held.name} : held.titles);
                    }
                }
            }
        }
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const std::vector<std::string> &titles : holding) {
            std::string name;
            for (const std::string &title : titles) {
                name += (name.empty() ? "" : "/") + title;
            }
            auto gone = std::make_shared<DeletePlaylistChange>(a.pioneerPath(), a.enginePath(), name, allLibraries);
            gone->onlyOf(domain::PlaylistPath::of(titles));
            changes.push_back(std::move(gone));
        }
        std::vector<DeleteTracksChange::Entry> entries;
        for (const auto &track : whole.going) {
            if (places.count(placeOf(track.filePath, a.root)) == 0) {
                continue;
            }
            DeleteTracksChange::Entry entry{track.filePath, track.title, track.artist, track.rows};
            entries.push_back(std::move(entry));
        }
        require(entries.size() == places.size(), "each track is A's");
        changes.push_back(std::make_shared<DeleteTracksChange>(a.pioneerPath(), a.enginePath(), std::move(entries)));
        const auto gone = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
        require(gone.error.isEmpty() && gone.skippedIds.isEmpty(), "A loses the tracks: " + gone.error.toStdString());
        return gone;
    };
    const auto undoOnA = [&](const SaveLoopResult &gone) {
        const auto back = testing::undoSave(gone, a.pioneerPath(), a.enginePath());
        require(back.error.isEmpty(), "A has them again: " + back.error.toStdString());
    };

    // 23. One track gone from A after staging, then one whose analysis file
    //     cannot be read: left out and named, the others in order.
    {
        bareAgain();
        const PreparedPlaylistExport ready = staged();
        const auto gone = deleteOnA({second});
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty(), "23: the others are saved: " + done.error.toStdString());
        expect(notesName(done, QStringLiteral("no longer")), "23: one note names the track and why: "
                                                                  + done.notes.join(QStringLiteral(" | ")).toStdString());
        expect(done.leftAloneIds.size() == 2 && done.skippedIds.size() == 2,
               "23: its import and its playlist entry are left alone, nothing else");
        int all = 0;
        int left = 0;
        for (const auto &change : ready.staging.changes) {
            all += change->unitsWritten();
            left += done.leftAloneIds.contains(change->id()) ? change->unitsWritten() : 0;
        }
        expect(all == static_cast<int>(inOrder.size()) && left == 1,
               "23: the summary counts tracks, one left out (" + std::to_string(left) + " of " + std::to_string(all) + ")");
        expect(!fs::exists(b.root / pathFromUtf8(second)), "23: no file of it on B");
        expectPlaylistOnB(playlist, without(second), "23");
        expectAsOnA(first, "23");
        undoOnA(gone);

        bareAgain();
        const PreparedPlaylistExport again = staged();
        const domain::Track row = *byPlace(readBack(a).rekordbox, a.root).at(key(first)).front();
        const fs::path dat = a.root / pathFromUtf8(row.analysisFile).relative_path();
        const fs::path away = dat.parent_path() / "away";
        fs::rename(dat, away);
        fs::create_directory(dat);
        const auto unread = saveOnB(again);
        fs::remove(dat);
        fs::rename(away, dat);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        expect(unread.error.isEmpty(), "23b: the others are saved: " + unread.error.toStdString());
        expect(notesName(unread, QStringLiteral("analysis file")), "23b: one note names the track and why: "
                                                                       + unread.notes.join(QStringLiteral(" | ")).toStdString());
        expectPlaylistOnB(playlist, without(first), "23b");

        bareAgain();
        const PreparedPlaylistExport third = staged();
        const fs::path audio = pathFromUtf8(fileOnA(first));
        const fs::path audioAway = audio.parent_path() / "away";
        fs::rename(audio, audioAway);
        const auto noFile = saveOnB(third);
        fs::rename(audioAway, audio);
        expect(noFile.error.isEmpty() && notesName(noFile, QStringLiteral("its file is no longer")),
               "23c: a track whose file is gone is left out: " + noFile.error.toStdString());
        expectPlaylistOnB(playlist, without(first), "23c");
    }
    std::cout << "case 23 (a track gone from A, or unreadable: left out, named, the others in order) done\n";

    // 24. Every track gone from A: nothing on B, no empty playlist, and the
    //     export can be saved once A has them again.
    {
        bareAgain();
        const PreparedPlaylistExport ready = staged();
        const auto bWas = databaseBytes(b);
        const auto gone = deleteOnA(std::set<std::string>(inOrder.begin(), inOrder.end()));
        const auto done = saveOnB(ready);
        expect(done.error.contains(QStringLiteral("none of the tracks still to be copied")) && done.appliedIds.isEmpty(),
               "24: refused, saying why: " + done.error.toStdString());
        expect(databaseBytes(b) == bWas, "24: B's libraries are as they were");
        undoOnA(gone);
        const auto later = saveOnB(ready);
        expect(later.error.isEmpty() && later.skippedIds.isEmpty(), "24: saved later: " + later.error.toStdString());
        expectPlaylistOnB(playlist, inOrder, "24");
    }
    std::cout << "case 24 (every track gone from A: nothing written, no empty playlist) done\n";

    // 25. Into a playlist B has, with tracks of its own: it keeps them,
    //     whether one track of the export is left out or all of them.
    {
        bareAgain();
        const domain::Track *own = nullptr;
        const Libraries now = readBack(b);
        const auto engineRows = byPlace(now.engine, b.root);
        const auto oneRows = byPlace(now.oneLibrary, b.root);
        for (const auto &track : now.rekordbox) {
            if (!track.filePath.empty() && oneRows.count(key(placeOf(track.filePath, b.root)))) {
                own = &track;
                break;
            }
        }
        require(own != nullptr, "25: B has a track of its own");
        const std::string ownPlace = placeOf(own->filePath, b.root);
        // The playlist of the export's name on B, with that one track.
        const auto ofRekordbox = [&] { return playlistOf(readBack(b).rekordbox, playlist, b.root); };
        for (const std::string &place : ofRekordbox()) {
            require(place == ownPlace, "25: the playlist on B is empty at first");
        }
        const auto made = testing::saveChanges({std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), playlist,
                                                                                       allLibraries),
                                                std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), playlist,
                                                                                      own->filePath, QString(), rekordboxOnes)},
                                               b.pioneerPath(), b.enginePath());
        require(made.error.isEmpty() && made.skippedIds.isEmpty(), "25: B's playlist has a track of its own");
        const PreparedPlaylistExport ready = staged(true);
        const auto bWas = databaseBytes(b);
        const auto all4 = deleteOnA(std::set<std::string>(inOrder.begin(), inOrder.end()));
        // B has the playlist in every library, so nothing is made: refused all
        // the same, on purpose (#513), in the words that claim nothing of an
        // empty playlist.
        require(ready.staging.createdIn.isEmpty(), "25: B has the playlist in every library, nothing is made");
        const auto none = saveOnB(ready);
        expect(!none.error.isEmpty() && databaseBytes(b) == bWas, "25: every track gone: B's playlist and libraries as they were");
        expect(none.error.startsWith(QStringLiteral("Nothing was exported, as none of the tracks still to be copied"))
                   && !none.error.contains(QStringLiteral("empty playlist")),
               "25: every track gone: refused in the general words: " + none.error.toStdString());
        undoOnA(all4);
        const auto gone = deleteOnA({second});
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.notes.size() == 1, "25: one left out, the others saved: " + done.error.toStdString());
        std::vector<std::string> wanted = without(second);
        wanted.insert(wanted.begin(), ownPlace);
        expect(ofRekordbox() == wanted, "25: its own track first, then the export's in order");
        undoOnA(gone);
    }
    std::cout << "case 25 (into a playlist B has: it keeps its tracks) done\n";

    // 25b. (#513) B has the seed's two tracks; every copy is left out at the
    //      save. The guard asks of the tracks that really go into the
    //      playlist, not of the export as a whole.
    {
        std::vector<std::string> copies;
        for (const std::string &place : inOrder) {
            if (std::find(seedPlaces.begin(), seedPlaces.end(), place) == seedPlaces.end()) {
                copies.push_back(place);
            }
        }
        require(copies.size() == 2, "25b: two tracks of the export are not the seed's");
        const auto seedOnB = [&] {
            bareAgain();
            PlaylistExportRequest seeding = requestFor(a, b, seed, probe, tags);
            PreparedPlaylistExport seeded = prepare(seeding, b);
            copyTheUnsure(seeding, seeded, std::set<std::string>(seedPlaces.begin(), seedPlaces.end()), 0, 0);
            const auto saved = testing::saveChanges(seeded.staging.changes, b.pioneerPath(), b.enginePath());
            require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "25b: the seed saves on B: " + saved.error.toStdString());
        };
        const auto copiesOnB = [&] {
            int there = 0;
            for (const std::string &place : copies) {
                there += fs::exists(b.root / pathFromUtf8(place)) ? 1 : 0;
            }
            return there;
        };
        const auto enginePlaylists = [&](const std::string &name) {
            return infrastructure::engine::enginePlaylistIdsByTitles(pathToUtf8(b.engine), {name}).size();
        };

        // B's tracks go in: the playlist is made with them alone, in A's
        // order, and keeps them in every library.
        {
            seedOnB();
            const PreparedPlaylistExport ready = staged();
            const auto gone = deleteOnA(std::set<std::string>(copies.begin(), copies.end()));
            const auto done = saveOnB(ready);
            expect(done.error.isEmpty() && done.notes.size() == 2,
                   "25b: B's two tracks go in, the copies left out: " + done.error.toStdString() + " | "
                       + done.notes.join(QStringLiteral(" | ")).toStdString());
            std::vector<std::string> kept;
            for (const std::string &place : inOrder) {
                if (std::find(copies.begin(), copies.end(), place) == copies.end()) {
                    kept.push_back(place);
                }
            }
            expectPlaylistOnB(playlist, kept, "25b (B's tracks in)");
            expect(copiesOnB() == 0, "25b: no file of a copy left out on B");
            undoOnA(gone);
        }

        // B has the playlist in both rekordbox libraries with the seed's two,
        // Engine not: those two are left out of the staging, and only the
        // copies would go into the Engine playlist made for them. With both
        // left out at the save that playlist would be made empty.
        {
            seedOnB();
            std::vector<std::shared_ptr<PendingChange>> changes{
                std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), playlist, rekordboxOnes)};
            for (const std::string &place : seedPlaces) {
                changes.push_back(std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), playlist,
                                                                        pathToUtf8(b.root / pathFromUtf8(place)), QString(),
                                                                        rekordboxOnes));
            }
            const auto made = testing::saveChanges(changes, b.pioneerPath(), b.enginePath());
            require(made.error.isEmpty() && made.skippedIds.isEmpty(), "25b: B's playlist in rekordbox's two: " + made.error.toStdString());
            require(enginePlaylists(playlist) == 0, "25b: B's Engine has no playlist of the export's name");
            const PreparedPlaylistExport ready = staged(true);
            require(ready.staging.addedToPlaylist.empty(), "25b: the staging puts none of B's tracks in");
            require(ready.staging.createdIn == QStringList{QStringLiteral("engine")},
                    "25b: the playlist is made in Engine alone (" + ready.staging.createdIn.join(QStringLiteral(", ")).toStdString()
                        + ")");
            int bLeftOut = 0;
            for (const auto &row : ready.rows) {
                bLeftOut += std::find(seedPlaces.begin(), seedPlaces.end(), placeOf(row.sourceFile, a.root)) != seedPlaces.end()
                                    && row.status != PlaylistExportRow::Status::Copy
                                ? 1
                                : 0;
            }
            std::cout << "  25b: rows of B's tracks not copied: " << bLeftOut << "\n";
            const auto bWas = databaseBytes(b);
            const auto gone = deleteOnA(std::set<std::string>(copies.begin(), copies.end()));
            const auto done = saveOnB(ready);
            std::cout << "  25b: error: " << done.error.toStdString() << "\n";
            std::cout << "  25b: notes: " << done.notes.join(QStringLiteral(" | ")).toStdString() << "\n";
            expect(!done.error.isEmpty() && done.appliedIds.isEmpty(), "25b: the save is refused, nothing applied");
            expect(done.error.contains(QStringLiteral("\"Export Check\"")), "25b: the refusal names the playlist");
            expect(done.error.contains(QStringLiteral("so that no empty playlist")) && done.error.contains(QStringLiteral("still to be copied")),
                   "25b: the refusal says why nothing was exported");
            expect(done.error.contains(QStringLiteral("export the playlist again")), "25b: the refusal says what to do");
            expect(databaseBytes(b) == bWas, "25b: B's libraries are as they were");
            // Asked after the bytes: it opens m.db as a writer would.
            const std::size_t inEngine = enginePlaylists(playlist);
            expect(inEngine == 0, "25b: no empty playlist made in Engine (" + std::to_string(inEngine) + " there)");
            expect(copiesOnB() == 0, "25b: no file of a copy on B");
            expect(playlistOf(readBack(b).rekordbox, playlist, b.root) == seedPlaces
                       || playlistOf(readBack(b).rekordbox, playlist, b.root)
                              == std::vector<std::string>{seedPlaces[1], seedPlaces[0]},
                   "25b: B's rekordbox playlist keeps its two tracks");
            undoOnA(gone);
            // A whole again: the export saves, and Engine's playlist holds the
            // copies.
            const auto later = saveOnB(ready);
            expect(later.error.isEmpty() && later.skippedIds.isEmpty(), "25b: saved later: " + later.error.toStdString());
            expect(enginePlaylists(playlist) == 1, "25b: Engine has the playlist once saved");
            expect(copiesOnB() == 2, "25b: both copies on B once saved");
        }
    }
    std::cout << "case 25b (every copy left out, B's tracks not going in: no empty playlist, the refusal names it) done\n";

    // 25c.-25h. (#528) The playlist is made with the first track that goes
    //      into it, so no save that ends without one leaves it empty.
    {
        const auto made = [&](const std::string &name) {
            const QString pioneer = b.pioneerPath();
            return playlistWhereabouts(pioneer, b.enginePath(), name).having;
        };
        const QString makes = CreatePlaylistChange::importIdFor(playlist);
        // Two of the tracks in all three libraries of B.
        const auto seedB = [&] {
            PlaylistExportRequest seeding = requestFor(a, b, seed, probe, tags);
            PreparedPlaylistExport seeded = prepare(seeding, b);
            copyTheUnsure(seeding, seeded, std::set<std::string>(seedPlaces.begin(), seedPlaces.end()), 0, 0);
            const auto saved = testing::saveChanges(seeded.staging.changes, b.pioneerPath(), b.enginePath());
            require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "25: the seed saves on B: " + saved.error.toStdString());
        };

        // 25c. The first track gone from A, and Cancel once that is found,
        //      or straight after the playlist's own turn.
        for (const bool atOnce : {false, true}) {
            const std::string when = atOnce ? "25c (cancelled at the playlist's turn)" : "25c (cancelled after the first track)";
            bareAgain();
            const PreparedPlaylistExport ready = staged();
            const auto gone = deleteOnA({first});
            QString last = makes;
            if (!atOnce) {
                bool after = false;
                for (const auto &change : ready.staging.changes) {
                    if (after && dynamic_cast<const AddToPlaylistChange *>(change.get()) != nullptr) {
                        last = change->id();
                        break;
                    }
                    after = after || change->id() == makes;
                }
                require(last != makes, when + ": the first track's entry is staged after the playlist");
            }
            bool pressed = false;
            setChangeAppliedHookForTesting([&](const QString &id, SaveContext &ctx) {
                if (id == last) {
                    application::CancellationToken press = ctx.cancel();
                    press.cancel();
                    pressed = true;
                }
            });
            const auto done = saveOnB(ready);
            setChangeAppliedHookForTesting({});
            expect(pressed && done.cancelled && done.error.isEmpty(), when + ": a cancel, no failure: " + done.error.toStdString());
            expect(made(playlist).isEmpty(), when + ": no empty playlist on B ("
                                                 + made(playlist).join(QStringLiteral(", ")).toStdString() + ")");
            expect(done.leftAloneIds.size() == 2, when + ": the first track left out, with its entry");
            expect(!done.appliedIds.contains(makes), when + ": the playlist still waits with its tracks");
            // The rest saved later, as the session keeps it: the playlist
            // comes with the first track of it.
            undoOnA(gone);
            PreparedPlaylistExport rest = ready;
            std::erase_if(rest.staging.changes, [&](const auto &change) { return done.appliedIds.contains(change->id()); });
            const auto later = saveOnB(rest);
            expect(later.error.isEmpty() && later.skippedIds.isEmpty(), when + ": the rest saves: " + later.error.toStdString());
            expectPlaylistOnB(playlist, without(first), when + ", the rest saved");
        }

        // 25d. Two of the tracks are on B when the export is staged and gone
        //      from it at the save, and the two copies are left out: nothing
        //      goes in, the others of the save would go on.
        {
            bareAgain();
            seedB();
            const PreparedPlaylistExport ready = staged();
            require(ready.staging.addedToPlaylist.size() == 2, "25d: B's two tracks are to go in");
            bareAgain();
            std::set<std::string> copies(inOrder.begin(), inOrder.end());
            for (const std::string &place : seedPlaces) {
                copies.erase(place);
            }
            const auto gone = deleteOnA(copies);
            const auto done = saveOnB(ready);
            expect(done.error.isEmpty() && !done.cancelled, "25d: no failure: " + done.error.toStdString());
            expect(made(playlist).isEmpty(), "25d: no empty playlist on B ("
                                                 + made(playlist).join(QStringLiteral(", ")).toStdString() + ")");
            expect(done.appliedIds.contains(makes) && done.leftAloneIds.contains(makes) && done.skippedIds.contains(makes),
                   "25d: the playlist counts as not made, and waits for nothing");
            expect(done.notes.filter(QStringLiteral("\"Export Check\" was not made, as it would be empty")).size() == 1,
                   "25d: one note says so: " + done.notes.join(QStringLiteral(" | ")).toStdString());
            expect(done.notes.filter(QStringLiteral("no longer on the stick")).isEmpty(),
                   "25d: none says the playlist was there: " + done.notes.join(QStringLiteral(" | ")).toStdString());
            undoOnA(gone);
        }

        // 25e. A track Engine has no row for: the playlist is made in the two
        //      libraries that have one, and in Engine only by a later track.
        {
            bareAgain();
            const Libraries now = readBack(b);
            const auto engineRows = byPlace(now.engine, b.root);
            const auto oneRows = byPlace(now.oneLibrary, b.root);
            std::string ownFile;
            std::string ownPlace;
            for (const auto &track : now.rekordbox) {
                const std::string place = track.filePath.empty() ? std::string() : placeOf(track.filePath, b.root);
                if (!place.empty() && oneRows.count(key(place)) && !engineRows.count(key(place))) {
                    ownFile = track.filePath;
                    ownPlace = place;
                    break;
                }
            }
            require(!ownFile.empty(), "25e: B has a track in its rekordbox libraries alone");
            const auto create = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), playlist, allLibraries);
            create->stageForImport();
            const auto add = std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), playlist, ownFile,
                                                                   QStringLiteral("Own"), allLibraries);
            add->stageForImport();
            const auto done = testing::saveChanges({create, add}, b.pioneerPath(), b.enginePath());
            expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "25e: saved: " + done.error.toStdString());
            const Libraries after = readBack(b);
            expect(playlistOf(after.rekordbox, playlist, b.root) == std::vector<std::string>{ownPlace}
                       && playlistOf(after.oneLibrary, playlist, b.root) == std::vector<std::string>{ownPlace},
                   "25e: the track is in the playlist in both rekordbox libraries");
            expect(!made(playlist).contains(QStringLiteral("engine")), "25e: no empty playlist in Engine");
            expect(done.notes.size() == 1 && done.notes.front().contains(QStringLiteral("was not made in Engine DJ, as it would be empty there")),
                   "25e: one note says so: " + done.notes.join(QStringLiteral(" | ")).toStdString());

            // The playlist of that name made by hand after it, in the same
            // save: that one is the person's own, empty as it is, and
            // nothing says it is not there.
            bareAgain();
            const auto byHand = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), playlist, allLibraries);
            const auto both = testing::saveChanges({create, add, byHand}, b.pioneerPath(), b.enginePath());
            expect(both.error.isEmpty() && both.notes.isEmpty() && made(playlist).size() == 3,
                   "25e: made by hand too: " + both.error.toStdString() + both.notes.join(QStringLiteral(" | ")).toStdString());

            // With no track for it, the import made nothing itself: its
            // playlist counts as skipped, the one made by hand as made.
            bareAgain();
            const auto alone = testing::saveChanges({create, byHand}, b.pioneerPath(), b.enginePath());
            expect(alone.error.isEmpty() && alone.notes.isEmpty() && made(playlist).size() == 3,
                   "25e: made by hand alone: " + alone.error.toStdString() + alone.notes.join(QStringLiteral(" | ")).toStdString());
            expect(alone.skippedIds == QStringList{create->id()} && alone.leftAloneIds.isEmpty(),
                   "25e: the import's is not counted as made: " + alone.skippedIds.join(QStringLiteral(" | ")).toStdString());
        }

        // 25f. In a folder made for it: no track goes in, and neither is
        //      made. One does, and both are, once each; Undo takes them away.
        //      The playlists stand in the order of their first entries, also
        //      where the first of those is left alone.
        {
            bareAgain();
            seedB();
            const std::string ownFile = pathToUtf8(b.root / pathFromUtf8(seedPlaces.front()));
            const std::string gone = pathToUtf8(b.root / "Contents" / "gone from B.mp3");
            const auto making = [&](const std::string &name) {
                const auto change = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Made For It/" + name,
                                                                           allLibraries);
                change->stageForImport();
                change->makeFoldersFrom({"Made For It", name});
                return change;
            };
            const auto adding = [&](const std::string &name, const std::string &file) {
                const auto change = std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), "Made For It/" + name,
                                                                          file, QStringLiteral("Own"), allLibraries);
                change->stageForImport();
                change->findByTitles({"Made For It", name});
                return change;
            };
            // Engine's folder marks, in a file of their own on the stick.
            const auto marks = [&] {
                std::map<std::string, std::string> files;
                const fs::path folder = b.root / "Seabass" / "engine-folders";
                if (fs::exists(folder)) {
                    for (const auto &entry : fs::directory_iterator(folder)) {
                        files[pathToUtf8(entry.path().filename())] = testing::fileBytes(entry.path());
                    }
                }
                return files;
            };
            const auto none = testing::saveChanges({making("One"), adding("One", gone)}, b.pioneerPath(), b.enginePath());
            expect(none.error.isEmpty() && none.notes.size() == 1, "25f: nothing goes in: " + none.error.toStdString());
            expect(made("Made For It/One").isEmpty() && made("Made For It").isEmpty(), "25f: no playlist and no folder made");

            const auto bWas = databaseBytes(b);
            const auto marksWere = marks();
            const auto done = testing::saveChanges(
                {making("Two"), making("One"), adding("One", gone), adding("One", ownFile), adding("Two", ownFile)},
                b.pioneerPath(), b.enginePath());
            expect(done.error.isEmpty() && done.skippedIds.size() == 1, "25f: saved but for the one gone: " + done.error.toStdString());
            expect(made("Made For It/One").size() == 3, "25f: made in its folder in all three");
            expect(marks() != marksWere, "25f: Engine's folder is marked as one");
            std::vector<std::string> order;
            for (const auto &node : playlistPathsIn("rekordbox", b.pioneerPath().toStdString()).nodes) {
                if (node.path.starts_with("Made For It")) {
                    order.push_back(node.path);
                }
            }
            std::erase(order, "Made For It");
            expect(order == std::vector<std::string>{"Made For It/One", "Made For It/Two"}, "25f: in the order of their first entries");
            const auto back = testing::undoSave(done, b.pioneerPath(), b.enginePath());
            expect(back.error.isEmpty() && made("Made For It/One").isEmpty() && made("Made For It/Two").isEmpty()
                       && made("Made For It").isEmpty(),
                   "25f: Undo takes the playlists and their folder away: " + back.error.toStdString());
            expect(databaseBytes(b) == bWas && marks() == marksWere, "25f: B's libraries and marks as they were before it");
        }

        // 25g. Made in the two libraries that have the first track, then
        //      Cancel: the playlist waits with the second track, and the
        //      next save makes it in Engine and there alone.
        {
            bareAgain();
            seedB();
            const Libraries now = readBack(b);
            const auto engineRows = byPlace(now.engine, b.root);
            const auto oneRows = byPlace(now.oneLibrary, b.root);
            std::string ownPlace;
            for (const auto &track : now.rekordbox) {
                const std::string place = track.filePath.empty() ? std::string() : placeOf(track.filePath, b.root);
                if (!place.empty() && oneRows.count(key(place)) && !engineRows.count(key(place))) {
                    ownPlace = place;
                    break;
                }
            }
            require(!ownPlace.empty(), "25g: B has a track in its rekordbox libraries alone");
            const std::string everywhere = seedPlaces.front();
            const auto create = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), playlist, allLibraries);
            create->stageForImport();
            const auto adding = [&](const std::string &place) {
                const auto change = std::make_shared<AddToPlaylistChange>(
                    b.pioneerPath(), b.enginePath(), playlist, pathToUtf8(b.root / pathFromUtf8(place)), QStringLiteral("Own"), allLibraries);
                change->stageForImport();
                return change;
            };
            const auto first = adding(ownPlace);
            const auto second = adding(everywhere);
            setChangeAppliedHookForTesting([&](const QString &id, SaveContext &ctx) {
                if (id == first->id()) {
                    application::CancellationToken press = ctx.cancel();
                    press.cancel();
                }
            });
            const auto cut = testing::saveChanges({create, first, second}, b.pioneerPath(), b.enginePath());
            setChangeAppliedHookForTesting({});
            expect(cut.cancelled && cut.error.isEmpty() && cut.appliedIds == QStringList{first->id()},
                   "25g: the first track landed, the playlist and the second wait: " + cut.appliedIds.join(QStringLiteral(" | ")).toStdString());
            expect(cut.notes.isEmpty() && made(playlist).size() == 2 && !made(playlist).contains(QStringLiteral("engine")),
                   "25g: made but in Engine, which is not told as final: " + cut.notes.join(QStringLiteral(" | ")).toStdString());
            const auto rest = testing::saveChanges({create, second}, b.pioneerPath(), b.enginePath());
            expect(rest.error.isEmpty() && rest.skippedIds.isEmpty() && rest.notes.isEmpty() && rest.appliedIds.size() == 2,
                   "25g: the rest saves: " + rest.error.toStdString() + rest.notes.join(QStringLiteral(" | ")).toStdString());
            const Libraries after = readBack(b);
            const std::vector<std::string> both{ownPlace, everywhere};
            expect(playlistOf(after.rekordbox, playlist, b.root) == both && playlistOf(after.oneLibrary, playlist, b.root) == both
                       && playlistOf(after.engine, playlist, b.root) == std::vector<std::string>{everywhere},
                   "25g: one playlist in each, with what it can hold");
        }

        // 25h. A library that cannot take the folder above the playlist
        //      refuses at the playlist's own turn, before any track.
        for (const std::string where : {"rekordbox", "onelibrary"}) {
            bareAgain();
            if (where == "rekordbox") {
                infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(b.pioneer / "rekordbox" / "export.pdb"));
                rows.createPlaylist(0, "In The Way", false);
                require(rows.commit(), "25h: a playlist where the folder would go");
            } else {
                infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(b.pioneer)).createPlaylist("", "In The Way", false);
            }
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
            const auto create = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "In The Way/List", allLibraries);
            create->stageForImport();
            create->makeFoldersFrom({"In The Way", "List"});
            bool wentOn = false;
            setChangeAppliedHookForTesting([&](const QString &, SaveContext &) { wentOn = true; });
            const auto refused = testing::saveChanges({create}, b.pioneerPath(), b.enginePath());
            setChangeAppliedHookForTesting({});
            expect(!wentOn && refused.appliedIds.isEmpty()
                       && refused.error.contains(QStringLiteral("where a folder would go")),
                   "25h: " + where + " refuses at the playlist's turn: " + refused.error.toStdString());
        }
    }
    std::cout << "case 25c-25h (no save leaves the playlist empty) done\n";

    // 26. A as a whole: pulled, then a library of it unreadable. Nothing is
    //     written to B, and the export saves once A reads again.
    {
        bareAgain();
        const PreparedPlaylistExport ready = staged();
        const auto bWas = databaseBytes(b);
        const fs::path away = a.root.parent_path() / "a-pulled";
        fs::rename(a.root, away);
        const auto pulled = saveOnB(ready);
        fs::rename(away, a.root);
        const auto refused = [&](const SaveLoopResult &done, const std::string &when) {
            expect(done.error.startsWith(QStringLiteral("The stick these tracks are copied from could not be read ("))
                       && done.appliedIds.isEmpty() && done.backups.empty(),
                   when + ": refused before anything is written: " + done.error.toStdString());
            expect(databaseBytes(b) == bWas && !fs::exists(b.root / pathFromUtf8(first)), when + ": B is as it was");
        };
        refused(pulled, "26 pulled");
        const fs::path pdb = a.pioneer / "rekordbox" / "export.pdb";
        const fs::path pdbAway = a.pioneer / "rekordbox" / "away";
        fs::rename(pdb, pdbAway);
        fs::create_directory(pdb);
        const auto damaged = saveOnB(ready);
        fs::remove(pdb);
        std::ofstream(pdb, std::ios::binary) << std::string(100, 'x');
        const auto garbage = saveOnB(ready);
        fs::remove(pdb);
        fs::rename(pdbAway, pdb);
        refused(damaged, "26 a folder in export.pdb's place");
        refused(garbage, "26 a damaged export.pdb");
        const fs::path db = pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(a.pioneer)));
        const std::string dbWas = testing::fileBytes(db);
        std::ofstream(db, std::ios::binary) << std::string(100, 'x');
        const auto otherOne = saveOnB(ready);
        std::ofstream(db, std::ios::binary) << dbWas;
        refused(otherOne, "26 a damaged exportLibrary.db");
        expect(otherOne.error.contains("its library in " + QString::fromStdString(domain::catalogDisplayName("onelibrary"))),
               "26: the library by the name the person knows: " + otherOne.error.toStdString());
        const auto later = saveOnB(ready);
        expect(later.error.isEmpty() && later.skippedIds.isEmpty(), "26: A back, it saves: " + later.error.toStdString());
        expectPlaylistOnB(playlist, inOrder, "26");
    }
    std::cout << "case 26 (A unreadable as a whole: nothing written, saved once A is back) done\n";

    // 27. A page has A's libraries cached, then another program commits to
    //     exportLibrary.db's log, the file itself as it was: the export
    //     takes what is there now, not the cached rows.
    {
        bareAgain();
        const std::string third = inOrder[2];
        const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(a.pioneer));
        const infrastructure::onelibrary::SqlCipherLibrary lib;
        infrastructure::onelibrary::SqlCipherDb log(lib, db, /*readOnly=*/false);
        log.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
        log.exec("PRAGMA journal_mode=WAL;");
        log.exec("PRAGMA wal_autocheckpoint=0;");
        const auto comments = [&](const std::string &comment) {
            log.exec("UPDATE content SET djComment = '" + comment + "' WHERE path = '/" + third + "';");
        };
        comments("");
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        const StickCatalogRead warm = readAllStickCatalogs(pathToUtf8(a.pioneer), application::NullProgressReporter::instance(),
                                                           application::CancellationToken::none());
        require(warm.failed.empty(), "27: A is cached");
        const std::string bytes = testing::fileBytes(pathFromUtf8(db));
        const auto time = fs::last_write_time(pathFromUtf8(db));
        comments("in the log alone");
        require(testing::fileBytes(pathFromUtf8(db)) == bytes && fs::last_write_time(pathFromUtf8(db)) == time,
                "27: only the log of exportLibrary.db changed");
        const PreparedPlaylistExport ready = staged();
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "27: it saves: " + done.error.toStdString());
        const Libraries now = readBack(b);
        for (const auto &[tracks, library] : {std::pair{&now.rekordbox, "export.pdb"}, std::pair{&now.oneLibrary, "OneLibrary"},
                                              std::pair{&now.engine, "Engine DJ"}}) {
            const auto rows = byPlace(*tracks, b.root);
            const auto row = rows.find(key(third));
            expect(row != rows.end() && row->second.front()->comment == "in the log alone",
                   std::string("27: ") + library + " has the comment A has now, not \""
                       + (row == rows.end() ? std::string("no row") : row->second.front()->comment) + "\"");
        }
        comments("");
        log.exec("PRAGMA journal_mode=DELETE;");
    }
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
    std::cout << "case 27 (A cached, then changed in a database's log alone: seen as the export is staged) done\n";

    // 28. An analysis file of A rewritten while the export is prepared,
    //     after its cues were read: B gets the cues that go with it.
    {
        bareAgain();
        const domain::Track row = *byPlace(readBack(a).rekordbox, a.root).at(key(second)).front();
        const fs::path folder = (a.root / pathFromUtf8(row.analysisFile).relative_path()).parent_path();
        const auto filesNow = [&] {
            std::map<fs::path, std::string> files;
            for (const auto &entry : fs::directory_iterator(folder)) {
                files[entry.path()] = testing::fileBytes(entry.path());
            }
            return files;
        };
        const auto before = filesNow();
        cueInAnalysisOnA(second, 5678.0, 5);
        const auto after = filesNow();
        require(before != after, "28: the cue is in the analysis files");
        const auto write = [&](const std::map<fs::path, std::string> &files) {
            for (const auto &[file, bytes] : files) {
                putBack(file, bytes);
            }
        };
        write(before);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        const PreparedPlaylistExport ready = staged(false, [&] { write(after); });
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "28: it saves: " + done.error.toStdString());
        expectAsOnA(second, "28");
    }
    std::cout << "case 28 (an analysis file rewritten between its cues and its stamp: seen) done\n";

    // Saves to B, Cancel pressed as A is read a second time.
    const auto saveCancelled = [&](const std::vector<std::shared_ptr<PendingChange>> &changes) {
        application::CancellationToken token;
        int pressed = 0;
        LibraryCatalogCache cache(
            [&, real = LibraryCatalogCache::realStageForTesting()](
                LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
                std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                application::ProgressReporter &progress, application::CancellationToken cancel) {
                if (application::pathIsAtOrUnder(path, pathToUtf8(a.root))) {
                    ++pressed;
                    token.cancel();
                }
                real(stage, format, path, tracks, notes, progress, cancel);
            },
            LibraryCatalogCache::realMtimeForTesting());
        LibraryCatalogCache::setInstanceForTesting(&cache);
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, b.pioneerPath(), b.enginePath());
        const SaveLoopResult done = runSaveLoop(changes, ctx);
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        require(pressed > 0, "Cancel was pressed during a second read of A");
        return done;
    };
    const auto saysItIsStaged = [](const SaveLoopResult &done) {
        return done.notes.size() == 1 && done.notes.front().contains(QStringLiteral("still staged"));
    };
    const auto rest = [](const PreparedPlaylistExport &ready, const SaveLoopResult &done) {
        std::vector<std::shared_ptr<PendingChange>> left;
        for (const auto &change : ready.staging.changes) {
            if (!done.appliedIds.contains(change->id())) {
                left.push_back(change);
            }
        }
        return left;
    };

    // 29. Cancel during a second read: a cancel, with words of its own, and
    //     never a failure. Before the first write nothing is written;
    //     between tracks the ones before it stay, as with any cancel;
    //     once the playlist is made, the track it was made for still lands.
    {
        bareAgain();
        PreparedPlaylistExport ready = staged();
        const auto bWas = databaseBytes(b);
        commentOnA(first, "before a cancel");
        const auto atStart = saveCancelled(ready.staging.changes);
        expect(atStart.cancelled && atStart.error.isEmpty() && atStart.appliedIds.isEmpty() && atStart.backups.empty(),
               "29a: cancelled, nothing applied: " + atStart.error.toStdString());
        expect(saysItIsStaged(atStart), "29a: and says what happened: " + atStart.notes.join(QStringLiteral(" | ")).toStdString());
        expect(databaseBytes(b) == bWas && !fs::exists(b.root / pathFromUtf8(first)), "29a: B is as it was");
        const auto later = saveOnB(ready);
        expect(later.error.isEmpty(), "29a: saved later: " + later.error.toStdString());
        expectPlaylistOnB(playlist, inOrder, "29a");
        expectAsOnA(first, "29a");

        bareAgain();
        ready = staged();
        cueInAnalysisOnA(second, 1357.0, 4);
        const auto between = saveCancelled(ready.staging.changes);
        expect(between.cancelled && between.error.isEmpty() && !between.rolledBack,
               "29b: a cancel, not a failure: " + between.error.toStdString());
        expect(saysItIsStaged(between), "29b: and says what happened: " + between.notes.join(QStringLiteral(" | ")).toStdString());
        expectPlaylistOnB(playlist, {first}, "29b");
        expect(!fs::exists(b.root / pathFromUtf8(second)), "29b: no file of the track it stopped at");
        const auto others = testing::saveChanges(rest(ready, between), b.pioneerPath(), b.enginePath());
        expect(others.error.isEmpty() && others.skippedIds.isEmpty(), "29b: the rest saved: " + others.error.toStdString());
        expectPlaylistOnB(playlist, inOrder, "29b, the rest");
        expectAsOnA(second, "29b, the rest");

        bareAgain();
        ready = staged();
        cueInAnalysisOnA(first, 2468.0, 3);
        const auto made = saveCancelled(ready.staging.changes);
        expect(made.cancelled && made.error.isEmpty() && !made.rolledBack,
               "29c: after the playlist was made, a cancel: " + made.error.toStdString());
        expectPlaylistOnB(playlist, {first}, "29c");
        expectAsOnA(first, "29c");
        const auto last = testing::saveChanges(rest(ready, made), b.pioneerPath(), b.enginePath());
        expect(last.error.isEmpty() && last.skippedIds.isEmpty(), "29c: the rest saved: " + last.error.toStdString());
        expectPlaylistOnB(playlist, inOrder, "29c, the rest");
    }
    std::cout << "case 29 (Cancel during a second read of A: a cancel, the rest still staged) done\n";

    // 30. An answer given on the page: with A as the last run found it, its
    //     libraries are not read again; an analysis file rewritten since,
    //     and they are.
    {
        bareAgain();
        PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
        PreparedPlaylistExport ready = prepare(request, b);
        require(ready.moment != nullptr, "30: the run says what it read");
        int cueReads = 0;
        LibraryCatalogCache cache(
            [&, real = LibraryCatalogCache::realStageForTesting()](
                LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
                std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                application::ProgressReporter &progress, application::CancellationToken cancel) {
                cueReads += application::pathIsAtOrUnder(path, pathToUtf8(a.root)) && stage != LibraryCatalogCache::Detail::Tracks;
                real(stage, format, path, tracks, notes, progress, cancel);
            },
            LibraryCatalogCache::realMtimeForTesting());
        LibraryCatalogCache::setInstanceForTesting(&cache);
        const auto readsInARun = [&] {
            cueReads = 0;
            request.earlier = ready.moment;
            ready = prepare(request, b);
            return cueReads;
        };
        readsInARun();  // this cache is new: it holds nothing yet
        expect(readsInARun() == 0, "30: A as it was is not read again");
        cueInAnalysisOnA(second, 4321.0, 2);
        expect(readsInARun() > 0, "30: A with an analysis file rewritten is");
        LibraryCatalogCache::setInstanceForTesting(nullptr);
    }
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
    std::cout << "case 30 (an answer on the page: A read again only where it changed) done\n";

    // 31. Names that differ only in letter case or accent form (#435), on
    //     whatever the scratch disk keeps apart, found out by trying it: a
    //     case-sensitive disk holds a case pair, one that folds case but
    //     keeps accents (NTFS) a composed and a decomposed name, and one
    //     that folds both (APFS) only one of them, so there the export
    //     goes the ordinary way. B has export.pdb only, so that its rows
    //     can be written with a second spelling.
    //     a. B has two files at the place of A's track, the same size, the
    //        wrong one's rows first: B's playlist gets the one spelled
    //        like A's.
    //     b. B has two files at the place of A's track, neither spelled
    //        like it: left out, saying so, and nothing copied.
    //     c. A has two files at the place of one of B's, the same size, the
    //        other one first in the playlist: B's file goes to the one
    //        spelled like it, the other is left out.
    {
        const std::string composed = "Caf\u00e9 Intro.mp3";
        const fs::path probing = b.root.parent_path() / "case31-probe";
        fs::remove_all(probing);
        fs::create_directories(probing);
        std::ofstream(probing / pathFromUtf8(composed)) << 'a';
        const bool foldsCase = fs::exists(probing / pathFromUtf8("caf\u00e9 intro.mp3"));
        const bool foldsAccents = fs::exists(probing / pathFromUtf8("Cafe\u0301 Intro.mp3"));
        // The other spelling, and one that is neither, by what the disk
        // keeps apart; none where it keeps nothing apart.
        std::string other;
        const std::string neither = "CAF\u00c9 INTRO.mp3";
        if (!foldsCase) {
            other = "caf\u00e9 intro.mp3";
        } else if (!foldsAccents) {
            other = "Cafe\u0301 Intro.mp3";
        }
        if (!other.empty()) {
            std::ofstream(probing / pathFromUtf8(other)) << 'b';
            require(std::distance(fs::directory_iterator(probing), fs::directory_iterator()) == 2,
                    "31: the scratch disk keeps \"" + other + "\" beside \"" + composed + "\"");
        } else {
            std::ofstream(probing / pathFromUtf8("caf\u00e9 intro.mp3")) << 'b';
            std::ofstream(probing / pathFromUtf8("Cafe\u0301 Intro.mp3")) << 'c';
            require(std::distance(fs::directory_iterator(probing), fs::directory_iterator()) == 1,
                    "31: a scratch disk that folds case and accents holds one file of the three spellings");
        }
        fs::remove_all(probing);
        std::cout << "  31: the scratch disk " << (other.empty() ? "folds case and accents"
                                                   : foldsCase ? "folds case, keeps accents apart"
                                                               : "keeps letter case apart")
                  << "\n";

        // A folder of each run's own on both sticks: A keeps the rows of
        // the runs before.
        std::string folder;
        const std::string plainName = "Plain 435.mp3";
        // A stand-in file of the one size every file here has, its own tag
        // making its bytes its own.
        int planted = 0;
        const auto plantOn = [&](const fs::path &root, const std::string &name) {
            const fs::path file = root / pathFromUtf8(folder) / pathFromUtf8(name);
            fs::create_directories(file.parent_path());
            fs::copy_file(standInAudio, file, fs::copy_options::overwrite_existing);
            std::string tag = "TAG435 " + std::to_string(++planted);
            tag.resize(128, '\0');
            std::ofstream(file, std::ios::binary | std::ios::app) << tag;
            return file;
        };
        // Rows in export.pdb for `names` under the folder, in that order. The
        // writer takes no second name of one key, so such a row goes in
        // under a stand-in of the same length, put right in the bytes after
        // (export.pdb spells a string in UTF-8 or UTF-16LE).
        // The one size every planted file has; a row of a file not there
        // records it too.
        const std::uintmax_t plantedSize = fs::file_size(standInAudio) + 128;
        std::map<std::string, double> bpmOf;
        const auto addRows = [&](const fs::path &pioneer, const fs::path &root, const std::vector<std::string> &names,
                                 std::set<std::string> keys = {}) {
            if (names.empty()) {
                return;
            }
            std::vector<std::pair<std::string, std::string>> standIns;
            {
                infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
                for (const std::string &name : names) {
                    std::string spelled = name;
                    for (char letter = 'z'; !keys.insert(key(spelled)).second; --letter) {
                        spelled[spelled.size() - 5] = letter;
                    }
                    if (spelled != name) {
                        standIns.emplace_back(spelled, name);
                    }
                    infrastructure::rekordbox::PdbRowWriter::NewTrack row;
                    row.pathOnStick = "/" + folder + "/" + spelled;
                    row.title = name == plainName ? "Plain 435" : key(name).find("intro") != std::string::npos ? "Intro 435" : name;
                    row.artist = "Spellings";
                    row.durationSeconds = 200;
                    const fs::path file = root / pathFromUtf8(folder) / pathFromUtf8(name);
                    row.fileSizeBytes = fs::exists(file) ? fs::file_size(file) : plantedSize;
                    const auto bpm = bpmOf.find(name);
                    row.bpm = bpm == bpmOf.end() ? 120.0 : bpm->second;
                    row.date = "2026-12-24";
                    pdb.addTrack(row);
                }
                const bool committed = pdb.commit();
                require(committed, "31: export.pdb takes the rows: " + pdb.commitRefusal());
            }
            if (standIns.empty()) {
                return;
            }
            const fs::path exportPdb = pioneer / "rekordbox" / "export.pdb";
            std::ifstream in(exportPdb, std::ios::binary);
            std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            in.close();
            const auto utf16 = [](const std::string &text) {
                const QString wide = QString::fromUtf8(text.c_str());
                return std::string(reinterpret_cast<const char *>(wide.utf16()), static_cast<std::size_t>(wide.size()) * 2);
            };
            for (const auto &[standIn, name] : standIns) {
                std::size_t patched = 0;
                for (const auto &[from, to] : {std::pair(standIn, name), std::pair(utf16(standIn), utf16(name))}) {
                    require(from.size() == to.size(), "31: a stand-in is as long as its name");
                    for (auto at = bytes.find(from); at != std::string::npos; at = bytes.find(from, at + to.size())) {
                        bytes.replace(at, to.size(), to);
                        ++patched;
                    }
                }
                require(patched > 0, "31: the stand-in for \"" + name + "\" is in export.pdb");
            }
            std::ofstream(exportPdb, std::ios::binary | std::ios::trunc) << bytes;
        };
        const fs::path awayEngine = b.root.parent_path() / "case31-engine-away";
        const fs::path oneLibraryDb = pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(b.pioneer)));
        const fs::path awayOneLibrary = b.root.parent_path() / "case31-onelibrary-away";
        int run = 0;
        // A's playlist of `onA` (in that order) exported to B holding
        // `onB` (rows in that order), each file planted; the rows of the
        // prepared export, by the name of A's file, and B's playlist after
        // the save.
        struct Exported
        {
            PreparedPlaylistExport prepared;
            std::map<std::string, PlaylistExportRow> rows;
            std::vector<std::string> onB;
            std::set<std::string> filesOnB;
            // B's playlist in OneLibrary and Engine, where B keeps them.
            std::vector<std::string> onBOneLibrary;
            std::vector<std::string> onBEngine;
        };
        struct Setup
        {
            std::vector<std::string> onA;      // A's playlist, in order
            std::vector<std::string> alsoOnA;  // on A with rows, not in the playlist
            std::vector<std::string> onB;      // B's files with rows, in that order
            std::vector<std::string> goneOnB;  // rows on B after those, of no file
            std::map<std::string, std::string> copiedFromA;  // B's file -> A's whose bytes it holds
            bool playlistOnB = false;  // B has the playlist already: its missing tracks are added
            bool allLibraries = false;  // B keeps its Engine library and OneLibrary
            bool unlookableOnB = false;  // goneOnB's names are links that cannot be looked at
            // With allLibraries: A's playlist is exported to B once first
            // (copied into all three libraries), then these are planted
            // on B with rows in export.pdb alone.
            std::vector<std::string> laterOnB;
            // With laterOnB: Engine rows of no file under these names,
            // copied from the row of A's first file (#435 review, R1).
            std::vector<std::string> goneInEngine;
        };
        const std::string mDb = pathToUtf8(b.engine / "Database2" / "m.db");
        // Engine's row of `file` in this run's folder copied as `name`'s,
        // with no file planted: the stored path ends in `name` alone.
        const auto copyEngineRow = [&](const std::string &file, const std::string &name, const std::string &path) {
            const std::string columns =
                "length, fileBytes, title, artist, albumArtId, rating, fileType, isAnalyzed, dateCreated, dateAdded, "
                "isAvailable, isMetadataOfPackedTrackChanged, isPerfomanceDataOfPackedTrackChanged, isMetadataImported, "
                "pdbImportKey, isBeatGridLocked, originDatabaseUuid, streamingFlags, explicitLyrics, lastEditTime, isPlayed";
            const std::string tail = "/" + folder + "/" + file;
            require(testing::sqlExec(mDb, "INSERT INTO Track (path, filename, " + columns + ") SELECT " + path + ", '" + name
                                              + "', " + columns + " FROM Track WHERE substr(path, -length('" + tail
                                              + "')) = '" + tail + "' AND filename = '" + file + "'")
                        && testing::sqlScalar(mDb, "SELECT count(*) FROM Track WHERE filename = '" + name + "' AND substr(path, -length('/"
                                                       + folder + "/" + name + "')) = '/" + folder + "/" + name + "'")
                               >= 1,
                    "31: Engine takes the row of \"" + name + "\"");
        };
        const auto exportWith = [&](const Setup &setup) {
            bareAgain();
            const std::string name = "Spellings 435 " + std::to_string(++run);
            folder = "Contents/" + name;
            if (!setup.allLibraries) {
                fs::remove_all(awayEngine);
                fs::rename(b.engine, awayEngine);
                fs::remove_all(awayOneLibrary);
                fs::rename(oneLibraryDb, awayOneLibrary);
            }
            std::vector<std::string> allOnA = setup.onA;
            allOnA.insert(allOnA.end(), setup.alsoOnA.begin(), setup.alsoOnA.end());
            for (const std::string &file : allOnA) {
                // Audio the stand-in probe reads, as a copy needs it.
                domain::Track audio;
                audio.durationSeconds = 200;
                sourceTracks[key(pathToUtf8(plantOn(a.root, file)))] = audio;
            }
            for (const std::string &file : setup.onB) {
                if (const auto from = setup.copiedFromA.find(file); from != setup.copiedFromA.end()) {
                    const fs::path there = b.root / pathFromUtf8(folder) / pathFromUtf8(file);
                    fs::create_directories(there.parent_path());
                    fs::copy_file(a.root / pathFromUtf8(folder) / pathFromUtf8(from->second), there);
                } else {
                    plantOn(b.root, file);
                }
            }
            std::vector<std::string> rowsOnB = setup.onB;
            rowsOnB.insert(rowsOnB.end(), setup.goneOnB.begin(), setup.goneOnB.end());
            addRows(b.pioneer, b.root, rowsOnB);
            if (setup.unlookableOnB) {
                for (const std::string &file : setup.goneOnB) {
                    require(testing::makeUnlookable(b.root / pathFromUtf8(folder) / pathFromUtf8(file)),
                            "31: a file the stick cannot look at");
                }
            }
            const QStringList pdbOnly{QStringLiteral("rekordbox")};
            const QString targetEngine = setup.allLibraries ? b.enginePath() : QString();
            if (setup.playlistOnB) {
                const QStringList libraries = setup.allLibraries
                                                  ? QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")}
                                                  : pdbOnly;
                const auto made = testing::saveChanges(
                    {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), targetEngine, name, libraries, 1)}, b.pioneerPath(),
                    targetEngine);
                require(made.error.isEmpty(), "31: B gets the playlist first: " + made.error.toStdString());
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
            }
            std::vector<std::shared_ptr<PendingChange>> changes;
            changes.push_back(std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), name, pdbOnly,
                                                                     static_cast<int>(setup.onA.size()) + 1));
            const std::string first = name + " first";
            if (!setup.laterOnB.empty()) {
                changes.push_back(std::make_shared<CreatePlaylistChange>(a.pioneerPath(), a.enginePath(), first, pdbOnly,
                                                                         static_cast<int>(setup.onA.size()) + 2));
            }
            for (const std::string &file : setup.onA) {
                const std::string onA = pathToUtf8(a.root / pathFromUtf8(folder) / pathFromUtf8(file));
                changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), name, onA, QString(), pdbOnly));
                if (!setup.laterOnB.empty()) {
                    changes.push_back(std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), first, onA, QString(), pdbOnly));
                }
            }
            addRows(a.pioneer, a.root, allOnA);
            const auto made = testing::saveChanges(changes, a.pioneerPath(), a.enginePath());
            require(made.error.isEmpty() && made.skippedIds.isEmpty(), "31: A gets the playlist: " + made.error.toStdString());
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
            if (!setup.laterOnB.empty()) {
                PlaylistExportRequest copying = requestFor(a, b, first, probe, tags);
                copying.sourceFormat = "rekordbox";
                const PreparedPlaylistExport copied = prepare(copying, b);
                require(copied.refusal.empty() && copied.staged && copied.toCopy == static_cast<int>(setup.onA.size()),
                        "31: A's files copied to B first: " + copied.refusal);
                const auto saved = testing::saveChanges(copied.staging.changes, b.pioneerPath(), b.enginePath());
                require(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "31: the first export saves: " + saved.error.toStdString());
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                std::set<std::string> keys;
                for (const std::string &file : setup.onA) {
                    keys.insert(key(file));
                }
                for (const std::string &file : setup.laterOnB) {
                    plantOn(b.root, file);
                }
                addRows(b.pioneer, b.root, setup.laterOnB, keys);
                for (const std::string &gone : setup.goneInEngine) {
                    copyEngineRow(setup.onA.front(), gone,
                                  "substr(path, 1, length(path) - length(filename)) || '" + gone + "'");
                }
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
            }
            PlaylistExportRequest request = requestFor(a, b, name, probe, tags);
            request.sourceFormat = "rekordbox";
            if (!setup.allLibraries) {
                request.targetEnginePath.clear();
            }
            if (setup.playlistOnB) {
                request.choices.existing = PlaylistExportChoices::Existing::AddMissing;
            }
            Exported exported;
            exported.prepared = prepare(request, b);
            for (const auto &row : exported.prepared.rows) {
                exported.rows[pathToGenericUtf8(pathFromUtf8(row.sourceFile)).substr(pathToGenericUtf8(a.root).size() + folder.size() + 2)] = row;
            }
            const auto inFolder = [&](const std::vector<std::string> &places) {
                std::vector<std::string> names;
                for (const std::string &place : places) {
                    names.push_back(place.substr(folder.size() + 1));
                }
                return names;
            };
            if (exported.prepared.refusal.empty() && exported.prepared.staged) {
                const auto saved = testing::saveChanges(exported.prepared.staging.changes, b.pioneerPath(), targetEngine);
                expect(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "31: the export saves: " + saved.error.toStdString());
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                if (setup.allLibraries) {
                    for (const auto &catalog : readStick(b)) {
                        const auto places = inFolder(playlistOf(catalog.tracks, name, b.root));
                        (catalog.format == "rekordbox"    ? exported.onB
                         : catalog.format == "onelibrary" ? exported.onBOneLibrary
                                                          : exported.onBEngine) = places;
                    }
                } else {
                    exported.onB = inFolder(
                        playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(b.pioneer)).readAll(), name, b.root));
                }
            }
            for (const auto &entry : fs::directory_iterator(b.root / pathFromUtf8(folder))) {
                exported.filesOnB.insert(pathToUtf8(entry.path().filename()));
            }
            if (!setup.allLibraries) {
                fs::rename(awayEngine, b.engine);
                fs::rename(awayOneLibrary, oneLibraryDb);
            }
            return exported;
        };
        const auto exportOf = [&](const std::vector<std::string> &onA, const std::vector<std::string> &onB) {
            return exportWith(Setup{onA, {}, onB, {}, {}, false, false});
        };
        const auto statusOf = [](const Exported &exported, const std::string &file) {
            const auto row = exported.rows.find(file);
            return row == exported.rows.end() ? std::optional<PlaylistExportRow::Status>() : std::optional(row->second.status);
        };
        const auto reasonOf = [](const Exported &exported, const std::string &file) {
            const auto row = exported.rows.find(file);
            return row == exported.rows.end() ? std::string() : row->second.reason;
        };
        const auto saysWhy = [&](const Exported &exported, const std::string &file) {
            const std::string why = reasonOf(exported, file);
            return why.find("differ only in capitals or accents") != std::string::npos
                   && why.find("left out") != std::string::npos && why.find("by hand") != std::string::npos
                   && why.find("--") == std::string::npos && why.find("\u2014") == std::string::npos;
        };

        // The other stick has only another of A's files: nothing there to
        // add by hand.
        const auto saysCopyFirst = [&](const Exported &exported, const std::string &file) {
            const std::string why = reasonOf(exported, file);
            return why.find("differ only in capitals or accents") != std::string::npos
                   && why.find("copied there first") != std::string::npos && why.find("left out") != std::string::npos
                   && why.find("by hand") == std::string::npos && why.find("--") == std::string::npos
                   && why.find("\u2014") == std::string::npos;
        };

        if (other.empty()) {
            // The ordinary way: B's one file is A's track.
            const Exported plain = exportOf({composed, plainName}, {composed, plainName});
            expect(statusOf(plain, composed) == PlaylistExportRow::Status::OnTarget && plain.prepared.leftOut == 0,
                   "31: on a disk that folds both, the track is found on B: " + reasonOf(plain, composed));
            expect(plain.onB == std::vector<std::string>{composed, plainName}, "31: and B's playlist holds it");
            std::cout << "case 31 (a disk that folds case and accents: the export goes the ordinary way) done\n";
        } else {
            // a.
            const Exported exact = exportOf({composed, plainName}, {other, composed, plainName});
            expect(statusOf(exact, composed) == PlaylistExportRow::Status::OnTarget && exact.prepared.leftOut == 0,
                   "31a: the track spelled like A's is found on B: " + reasonOf(exact, composed));
            expect(exact.onB == std::vector<std::string>{composed, plainName},
                   "31a: B's playlist holds the file spelled like A's, not the other one");
            std::cout << "case 31a (two files at the place on B: the one spelled like A's) done\n";

            // b.
            const Exported unknown = exportOf({neither, plainName}, {other, composed, plainName});
            expect(statusOf(unknown, neither) == PlaylistExportRow::Status::LeftOut && saysWhy(unknown, neither),
                   "31b: neither spelled like A's: left out, saying why: " + reasonOf(unknown, neither));
            expect(reasonOf(unknown, neither).find(other) != std::string::npos
                       && reasonOf(unknown, neither).find(composed) != std::string::npos,
                   "31b: both of B's files named");
            expect(unknown.prepared.toCopy == 0 && unknown.prepared.bytesToCopy == 0
                       && statusOf(unknown, plainName) == PlaylistExportRow::Status::OnTarget,
                   "31b: nothing copied, the plain track found");
            expect(unknown.onB == std::vector<std::string>{plainName}, "31b: B's playlist holds only the plain track");
            expect(unknown.filesOnB == std::set<std::string>{other, composed, plainName}, "31b: no file added on B");
            std::cout << "case 31b (two files at the place on B, neither spelled like A's: left out) done\n";

            // c.
            const Exported mirror = exportOf({other, composed, plainName}, {composed, plainName});
            expect(statusOf(mirror, composed) == PlaylistExportRow::Status::OnTarget,
                   "31c: A's track spelled like B's file takes it: " + reasonOf(mirror, composed));
            expect(statusOf(mirror, other) == PlaylistExportRow::Status::LeftOut && saysCopyFirst(mirror, other),
                   "31c: A's other track is left out, saying why: " + reasonOf(mirror, other));
            expect(mirror.onB == std::vector<std::string>{composed, plainName},
                   "31c: B's playlist holds B's file once, for A's track spelled like it");
            expect(mirror.filesOnB == std::set<std::string>{composed, plainName}, "31c: no file added on B");
            std::cout << "case 31c (two files at the place on A, one on B: the one spelled like it) done\n";

            // d. Only one of A's two files in the playlist (#435 review,
            //    M1): B's one file is its only when spelled like it.
            const Exported lone = exportWith(Setup{{other, plainName}, {composed}, {composed, plainName}, {}, {}, false, false});
            expect(statusOf(lone, other) == PlaylistExportRow::Status::LeftOut && saysCopyFirst(lone, other),
                   "31d: the one of A's pair not spelled like B's file is left out, saying why: " + reasonOf(lone, other));
            expect(lone.prepared.toCopy == 0 && lone.onB == std::vector<std::string>{plainName}
                       && lone.filesOnB == std::set<std::string>{composed, plainName},
                   "31d: nothing copied, B's playlist holds only the plain track");
            const Exported loneAlike = exportWith(Setup{{composed, plainName}, {other}, {composed, plainName}, {}, {}, false, false});
            expect(statusOf(loneAlike, composed) == PlaylistExportRow::Status::OnTarget
                       && loneAlike.onB == std::vector<std::string>{composed, plainName},
                   "31d: the one spelled like B's file takes it: " + reasonOf(loneAlike, composed));
            const Exported loneNeither = exportWith(Setup{{composed, plainName}, {other}, {neither, plainName}, {}, {}, false, false});
            expect(statusOf(loneNeither, composed) == PlaylistExportRow::Status::LeftOut && saysWhy(loneNeither, composed),
                   "31d: B's file spelled like neither of A's: left out, saying why: " + reasonOf(loneNeither, composed));
            // An ordinary track, one file on A: B's other spelling is it.
            const Exported ordinary = exportWith(Setup{{composed, plainName}, {}, {neither, plainName}, {}, {}, false, false});
            expect(statusOf(ordinary, composed) == PlaylistExportRow::Status::OnTarget
                       && ordinary.onB == std::vector<std::string>{neither, plainName},
                   "31d: one file on each side in two spellings is one track, as before: " + reasonOf(ordinary, composed));
            std::cout << "case 31d (one of A's two files in the playlist: taken only when spelled alike) done\n";

            // e. B's playlist there already (Add missing), and its file
            //    can't be told: no advice to add it by hand, which could
            //    put it there twice (#435 review, N2).
            const Exported adding = exportWith(Setup{{neither, plainName}, {}, {other, composed, plainName}, {}, {}, true, false});
            const std::string addingWhy = reasonOf(adding, neither);
            expect(statusOf(adding, neither) == PlaylistExportRow::Status::LeftOut
                       && addingWhy.find("may hold it already") != std::string::npos
                       && addingWhy.find("by hand") == std::string::npos,
                   "31e: left out, without advice to add it by hand: " + addingWhy);
            expect(adding.onB == std::vector<std::string>{plainName}, "31e: B's playlist gets the plain track");
            std::cout << "case 31e (B's playlist there already: no advice to add by hand) done\n";

            // f. The very same file as A's, under another name, at a key
            //    B spells twice (the AlreadyOnStick branch): B's rows of
            //    that very file are read, not the other file's, whose
            //    tempo differs and would ask about it.
            const std::string elsewhere = "Elsewhere 435.mp3";
            bpmOf[other] = 140.0;
            const Exported same = exportWith(
                Setup{{elsewhere, plainName}, {}, {other, composed, plainName}, {}, {{composed, elsewhere}}, false, false});
            bpmOf.erase(other);
            const auto sameRow = same.rows.find(elsewhere);
            expect(statusOf(same, elsewhere) == PlaylistExportRow::Status::OnTarget && sameRow != same.rows.end()
                       && sameRow->second.reason == "the other stick has the very same file"
                       && pathFromUtf8(sameRow->second.targetFile).filename() == pathFromUtf8(composed),
                   "31f: the very same file found on B, by its own rows: " + reasonOf(same, elsewhere));
            expect(same.onB == std::vector<std::string>{composed, plainName} && same.prepared.toCopy == 0,
                   "31f: B's playlist holds that very file, nothing copied");
            std::cout << "case 31f (the very same file at a key B spells twice) done\n";

            // g. B keeps OneLibrary and Engine: A's file copied there into
            //    all three first, then the other spelling planted with a
            //    row in export.pdb alone. Every library's playlist gets
            //    the file spelled like A's.
            Setup everySetup{{composed, plainName}, {}, {}, {}, {}, false, true};
            everySetup.laterOnB = {other};
            const Exported every = exportWith(everySetup);
            expect(statusOf(every, composed) == PlaylistExportRow::Status::OnTarget,
                   "31g: found on B with all three libraries: " + reasonOf(every, composed));
            expect(every.onB == std::vector<std::string>{composed, plainName}
                       && every.onBOneLibrary == std::vector<std::string>{composed, plainName}
                       && every.onBEngine == std::vector<std::string>{composed, plainName},
                   "31g: rekordbox, OneLibrary and Engine each hold the file spelled like A's");
            std::cout << "case 31g (B with rekordbox, OneLibrary and Engine) done\n";

            if (!foldsCase) {
                // h. A third row on B whose file is gone (#435 review, S1):
                //    the exact spelling still wins, and the gone row is no
                //    second row of it.
                const Exported withGone = exportWith(Setup{{composed, plainName}, {}, {other, composed, plainName}, {neither}, {}, false, false});
                expect(statusOf(withGone, composed) == PlaylistExportRow::Status::OnTarget
                           && withGone.onB == std::vector<std::string>{composed, plainName},
                       "31h: a gone third row does not hide the exact spelling: " + reasonOf(withGone, composed));
                std::cout << "case 31h (a third row on B whose file is gone) done\n";

                // h, with Engine (#435 review, R1): B keeps all three
                //    libraries, and Engine has the third row whose file is
                //    gone. Engine's lookup at the save takes the row spelled
                //    like the file, as rekordbox and OneLibrary do, so every
                //    library's playlist gets it.
                Setup engineGoneSetup{{composed, plainName}, {}, {}, {}, {}, false, true};
                engineGoneSetup.laterOnB = {other};
                engineGoneSetup.goneInEngine = {neither};
                const Exported engineGone = exportWith(engineGoneSetup);
                expect(statusOf(engineGone, composed) == PlaylistExportRow::Status::OnTarget,
                       "31h: found on B with a gone third row in Engine: " + reasonOf(engineGone, composed));
                expect(engineGone.onB == std::vector<std::string>{composed, plainName}
                           && engineGone.onBOneLibrary == std::vector<std::string>{composed, plainName}
                           && engineGone.onBEngine == std::vector<std::string>{composed, plainName},
                       "31h: rekordbox, OneLibrary and Engine each hold the file spelled like A's");

                //    A second Engine row spelled like the file ("//" in
                //    it), beside the first and the gone one: which one the
                //    playlist should hold is not known; the gone one is
                //    another track's (#479), and not counted. Engine is left
                //    alone, and the save's summary says so, never the log
                //    alone.
                copyEngineRow(composed, composed, "replace(path, '/Contents/', '/Contents//')");
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
                const std::string twice = "Spellings 435 twice";
                const std::string onB = pathToUtf8(b.root / pathFromUtf8(folder) / pathFromUtf8(composed));
                const auto severalSaved = testing::saveChanges(
                    {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), twice, all, 1),
                     std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), twice, onB,
                                                           QStringLiteral("Intro 435"), all)},
                    b.pioneerPath(), b.enginePath());
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                const QString severalNotes = severalSaved.notes.join(QStringLiteral(" | "));
                expect(severalSaved.error.isEmpty()
                           && severalNotes.contains(QStringLiteral("was not added to \"Spellings 435 twice\" in Engine DJ"))
                           && severalNotes.contains(QStringLiteral("it has 2 rows for that file"))
                           && severalNotes.contains(QStringLiteral("Remove the extra one in Engine DJ, or look in Library "
                                                                   "Health if its file is missing, then add the track again."))
                           && !severalNotes.contains(QStringLiteral("was changed"))
                           && !severalNotes.contains(QStringLiteral("Clean Up")),
                       "31h: Engine left alone over two rows spelled alike and a gone one, said in the summary: "
                           + severalNotes.toStdString() + severalSaved.error.toStdString());
                std::vector<std::string> inTwice;
                for (const auto &catalog : readStick(b)) {
                    if (catalog.format == "engine") {
                        inTwice = playlistOf(catalog.tracks, twice, b.root);
                    }
                }
                expect(inTwice.empty(), "31h: Engine's playlist holds neither row");
                std::cout << "case 31h with Engine (a gone third row; two rows spelled alike said in the summary) done\n";

                //    A playlist that holds the file by another Engine row,
                //    one the stick says is that very file (as on a disk
                //    folding case, here by a folder listing that names only
                //    the first): adding the file by its own row finds it
                //    there already, never a second entry beside it (#435
                //    review, F2).
                const Exported fresh = exportWith(Setup{{composed, plainName}, {}, {}, {}, {}, false, true});
                expect(fresh.onBEngine == std::vector<std::string>{composed, plainName}, "31h: Engine gets the file first");
                const fs::path heldFolder = b.root / pathFromUtf8(folder);
                plantOn(b.root, other);
                copyEngineRow(composed, other, "substr(path, 1, length(path) - length(filename)) || '" + other + "'");
                const std::int64_t otherRow = testing::sqlScalar(
                    mDb, "SELECT id FROM Track WHERE filename = '" + other + "' AND substr(path, -length('/" + folder + "/" + other
                             + "')) = '/" + folder + "/" + other + "'");
                infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                    if (listed.lexically_normal() == heldFolder.lexically_normal()) {
                        names.erase(other);
                    }
                });
                const QStringList engineOnly{QStringLiteral("engine")};
                const std::string held = "Spellings 435 held";
                const std::string engineLibrary = b.enginePath().toStdString();
                const auto madeHeld = testing::saveChanges(
                    {std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), held, engineOnly, 1)},
                    b.pioneerPath(), b.enginePath());
                const auto heldLists = infrastructure::engine::enginePlaylistIdsAtPath(engineLibrary, held);
                require(madeHeld.error.isEmpty() && heldLists.size() == 1
                            && infrastructure::engine::insertIntoEnginePlaylistById(engineLibrary, heldLists.front(), otherRow,
                                                                                    std::nullopt),
                        "31h: Engine's playlist holds the other row of the file");
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                const auto heldSaved = testing::saveChanges(
                    {std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), held,
                                                           pathToUtf8(heldFolder / pathFromUtf8(composed)),
                                                           QStringLiteral("Intro 435"), engineOnly)},
                    b.pioneerPath(), b.enginePath());
                //    And a playlist an import makes (#528): the file's own
                //    row counts as one to make it for.
                const std::string firstOf = "Spellings 435 made";
                const auto makes = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), firstOf, engineOnly);
                makes->stageForImport();
                const auto goesIn = std::make_shared<AddToPlaylistChange>(b.pioneerPath(), b.enginePath(), firstOf,
                                                                          pathToUtf8(heldFolder / pathFromUtf8(composed)),
                                                                          QStringLiteral("Intro 435"), engineOnly);
                goesIn->stageForImport();
                const auto madeSaved = testing::saveChanges({makes, goesIn}, b.pioneerPath(), b.enginePath());
                infrastructure::paths::setFolderListingRuleForTesting({});
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
                const auto heldNow = infrastructure::engine::engineTrackIdsInPlaylistById(engineLibrary, heldLists.front());
                expect(heldSaved.error.isEmpty() && heldSaved.skippedIds.size() == 1
                           && heldNow == std::vector<std::int64_t>{otherRow},
                       "31h: in Engine's playlist already by the file's other row, not added beside it: "
                           + std::to_string(heldNow.size()) + " entries " + heldSaved.error.toStdString());
                const auto madeLists = infrastructure::engine::enginePlaylistIdsAtPath(engineLibrary, firstOf);
                expect(madeSaved.error.isEmpty() && madeSaved.notes.isEmpty() && madeLists.size() == 1
                           && infrastructure::engine::engineTrackIdsInPlaylistById(engineLibrary, madeLists.front()).size() == 1,
                       "31h: an import's playlist is made for a file with two rows in Engine: "
                           + madeSaved.notes.join(QStringLiteral(" | ")).toStdString() + madeSaved.error.toStdString());
                std::cout << "case 31h with Engine (held by another row of the same file: not added twice) done\n";

                //    A's track spelled like none of B's rows, beside the gone
                //    one: left out, and the reason counts and names only the
                //    two files there (the export's `gone`, #435 review R2).
                const std::string fourth = "Caf\u00e9 INTRO.mp3";
                const Exported noneAlike =
                    exportWith(Setup{{fourth, plainName}, {}, {other, composed, plainName}, {neither}, {}, false, false});
                const std::string noneWhy = reasonOf(noneAlike, fourth);
                expect(statusOf(noneAlike, fourth) == PlaylistExportRow::Status::LeftOut && saysWhy(noneAlike, fourth)
                           && noneWhy.find("two files") != std::string::npos && noneWhy.find(other) != std::string::npos
                           && noneWhy.find(composed) != std::string::npos && noneWhy.find(neither) == std::string::npos,
                       "31h: the gone row is neither counted nor named: " + noneWhy);
                std::cout << "case 31h (spelled like none of B's rows: the gone one not named) done\n";

                // i. A third row on B whose file the stick cannot look at
                //    (spellingUnsure): which file is which is not told, so
                //    the track is left out, saying so.
                Setup unsureSetup{{composed, plainName}, {}, {other, composed, plainName}, {neither}, {}, false, false};
                unsureSetup.unlookableOnB = true;
                const Exported unsure = exportWith(unsureSetup);
                expect(statusOf(unsure, composed) == PlaylistExportRow::Status::LeftOut && saysWhy(unsure, composed),
                       "31i: a row that cannot be told apart: left out, saying why: " + reasonOf(unsure, composed));
                expect(unsure.onB == std::vector<std::string>{plainName}, "31i: B's playlist holds only the plain track");
                std::cout << "case 31i (a third row on B that cannot be looked at) done\n";

                // j. A third row on B in a spelling B's folder does not
                //    list, though it opens (as on NTFS, the composed and the
                //    decomposed name listed, an upper case one asked): the
                //    staging's entry of rows that cannot be told keeps it
                //    out of a playlist it may already be in twice.
                const fs::path folded = b.root / "Contents" / ("Spellings 435 " + std::to_string(run + 1));
                infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                    if (listed.lexically_normal() == folded.lexically_normal()) {
                        names.erase(neither);
                    }
                });
                const Exported hidden = exportWith(Setup{{composed, plainName}, {}, {other, composed, plainName, neither}, {}, {}, false, false});
                infrastructure::paths::setFolderListingRuleForTesting({});
                std::cout << "  31j: " << (hidden.rows.count(composed) ? hidden.rows.at(composed).reason : std::string("no row")) << "\n";
                expect(statusOf(hidden, composed) == PlaylistExportRow::Status::LeftOut,
                       "31j: the track whose rows can't be told apart is left out: " + reasonOf(hidden, composed));
                expect(hidden.onB == std::vector<std::string>{plainName}, "31j: B's playlist holds only the plain track");
                std::cout << "case 31j (a row B's folder does not list) done\n";
            } else {
                std::cout << "  31h-31j need a disk that keeps letter case apart; this one folds it, and the accent pair "
                             "is covered by 31a to 31g\n";
            }
        }
    }
    // 32. Three tracks A's Engine library has too, in rows without a sample
    //     rate, beside files that tell none (#433): one with cues in
    //     rekordbox as well, which go along, and Engine's that stay behind
    //     are said; one with none there, which is left out and says why;
    //     and one with a stray cue only, which goes along as any other.
    {
        bareAgain();
        const std::string onlyEngine = inOrder[2];
        const std::string onlyStray = inOrder[3];
        const domain::Track cued = *byPlace(readBack(a).rekordbox, a.root).at(key(first)).front();
        const domain::Track uncued = *byPlace(readBack(a).rekordbox, a.root).at(key(onlyEngine)).front();
        require(!cued.cues.empty(), "32: rekordbox has cues of the first");
        const domain::Track stray = *byPlace(readBack(a).rekordbox, a.root).at(key(onlyStray)).front();
        for (const domain::Track &track : {uncued, stray}) {
            infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(a.pioneer)).writeHotCues(track.sourceId, {});
        }
        const auto rowInEngine = [&](const domain::Track &track, double positionMs) {
            infrastructure::engine::NewEngineTrack row;
            row.source.title = track.title;
            row.source.artist = track.artist;
            row.source.bpm = track.bpm;
            row.source.durationSeconds = track.durationSeconds;
            row.source.filePath = track.filePath;
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 5;
            cue.positionMs = positionMs;
            row.source.cues = {cue};
            row.sampleRateHz = 48000.0;
            row.realEngineLibraryPath = a.engineUtf8();
            infrastructure::engine::EngineTrackCover cover;
            std::string error;
            require(infrastructure::engine::createEngineTrack(a.engineUtf8(), row, &cover, &error) > 0,
                    "32: a row in A's Engine library: " + error);
        };
        const auto tellsNoRate = [](const domain::Track &track) {
            std::ofstream(pathFromUtf8(track.filePath), std::ios::binary | std::ios::trunc)
                << "tells no sample rate: " << track.filePath;
        };
        rowInEngine(cued, 33333.0);
        rowInEngine(uncued, 33333.0);
        // A stray cue is not written with a new row: it moves there after.
        rowInEngine(stray, 33333.0);
        {
            auto row = djinterop::engine::load_database(a.engineUtf8()).tracks_by_relative_path("../" + onlyStray);
            require(row.size() == 1, "32: the row that gets a stray cue");
            auto pads = row.front().hot_cues();
            pads.at(4)->sample_offset = 500.0 * 48.0;
            row.front().set_hot_cues(pads);
        }
        for (const domain::Track &track : {cued, uncued, stray}) {
            tellsNoRate(track);
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        const Libraries onA = readBack(a);
        require(byPlace(onA.rekordbox, a.root).at(key(onlyEngine)).front()->cues.empty()
                    && byPlace(onA.oneLibrary, a.root).at(key(onlyEngine)).front()->cues.empty(),
                "32: neither rekordbox library has cues of the other");
        for (const std::string &place : {first, onlyEngine, onlyStray}) {
            require(domain::anyCueAtAGuess(byPlace(onA.engine, a.root).at(key(place)).front()->cues),
                    "32: Engine's row has a cue placed at a guess");
        }
        const PreparedPlaylistExport ready = staged();
        expect(ready.leftOut == 1 && ready.toCopy == static_cast<int>(inOrder.size()) - 1,
               "32: one is left out, the others are to copy (" + std::to_string(ready.leftOut) + " left out)");
        for (const auto &row : ready.rows) {
            const bool isOut = row.status == PlaylistExportRow::Status::LeftOut;
            expect(isOut == (key(placeOf(row.sourceFile, a.root)) == key(onlyEngine)),
                   "32: the one only Engine has cues for");
            expect(!isOut || row.reason.find("the sample rate of its file could not be read") != std::string::npos,
                   "32: with the reason: " + row.reason);
        }
        const auto behind = [](const std::string &text) { return text.find("only Engine DJ has for") != std::string::npos; };
        const auto said = std::count_if(ready.warnings.begin(), ready.warnings.end(), behind);
        expect(said == 1 && std::any_of(ready.warnings.begin(), ready.warnings.end(), [&](const std::string &text) {
                   return behind(text) && text.find("\"" + cued.title + "\"") != std::string::npos;
               }),
               "32: one warning names the track whose Engine cues stay behind (" + std::to_string(said) + ")");
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), "32: it saves: " + done.error.toStdString());
        const auto notesBehind = [&behind](const auto &saved) {
            std::vector<std::string> notes;
            for (const QString &note : saved.notes) {
                if (behind(note.toStdString())) {
                    notes.push_back(note.toStdString());
                }
            }
            return notes;
        };
        expect(notesBehind(done).empty(), "32: what the overview said is not said again");
        expectPlaylistOnB(playlist, without(onlyEngine), "32");
        expectAsOnA(first, "32");
        expect(!fs::exists(b.root / pathFromUtf8(onlyEngine)), "32: no file of the one left out");

        // Engine's cues of the second come after the overview: Save reads
        // A again, takes rekordbox's and says so.
        bareAgain();
        const domain::Track later = *byPlace(readBack(a).rekordbox, a.root).at(key(second)).front();
        require(!later.cues.empty(), "32: rekordbox has cues of the second");
        tellsNoRate(later);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        const PreparedPlaylistExport before = staged();
        rowInEngine(later, 33333.0);
        const auto after = saveOnB(before);
        expect(after.error.isEmpty() && after.skippedIds.isEmpty(), "32: it saves after that: " + after.error.toStdString());
        const auto notes = notesBehind(after);
        expect(notes.size() == 1 && notes.front().find(later.title) != std::string::npos,
               "32: Save names the one track whose Engine cues stayed behind since (" + std::to_string(notes.size()) + ")");
        expectAsOnA(second, "32, after a second read");
    }
    std::cout << "case 32 (Engine's cues at a guessed sample rate: rekordbox's instead, else left out; both said) done\n";

    // 33. A track whose Engine row on A holds nothing but the main cue its
    //     analysis put on the first beat, as every track a player analysed
    //     and nobody cued there has (#465), here 1.4 s in, and rekordbox's
    //     hot cues: B gets rekordbox's in every library, Engine too, and no
    //     cue where Engine's main cue was. The row tells the main cue was
    //     never moved, wherever it lies.
    // 34. The same track with its main cue set by hand at 8 s (the stand-in
    //     file plays 10): a cue the DJ set, so Engine's go along.
    // 35. Set by hand at 500 ms: a cue Engine's row writer leaves out as
    //     junk, so it decides nothing: rekordbox's hot cues go along.
    // 36. The same with "Ignore cues at 0:00" off: it is a cue, written.
    // 37. Case 33 with A's m.db in write-ahead-log mode: neither preparing
    //     nor saving leaves anything beside it on A (#110), and the export
    //     is not refused for a change A did not have.
    const fs::path aDatabase2 = pathFromUtf8(a.engineUtf8()) / "Database2";
    const auto besideMDb = [&]() {
        std::string found;
        for (const char *name : {"m.db-wal", "m.db-shm", "m.db-journal"}) {
            if (fs::exists(aDatabase2 / name)) {
                found += std::string(found.empty() ? "" : ", ") + name;
            }
        }
        return found;
    };
    const auto mainCueAlone = [&](const std::string &name, double mainCueMs, bool untouched, bool expectEngines,
                                  bool wal = false) {
        bareAgain();
        const domain::Track cued = *byPlace(readBack(a).rekordbox, a.root).at(key(first)).front();
        require(!cued.cues.empty(), name + ": rekordbox has cues of the track");
        // Its file a stand-in that tells its sample rate again (case 32
        // left one that tells none).
        {
            const fs::path file = pathFromUtf8(cued.filePath);
            fs::copy_file(standInAudio, file, fs::copy_options::overwrite_existing);
            std::string tag = "TAG" + placeOf(cued.filePath, a.root);
            tag.resize(128, '\0');
            std::ofstream(file, std::ios::binary | std::ios::app) << tag;
        }
        std::int64_t rowId = 0;
        {
            auto rows = djinterop::engine::load_database(a.engineUtf8()).tracks_by_relative_path("../" + first);
            require(rows.size() == 1, name + ": the track's row in A's Engine library");
            auto &row = rows.front();
            row.set_sample_rate(44100.0);
            auto pads = row.hot_cues();
            for (auto &pad : pads) {
                pad.reset();
            }
            row.set_hot_cues(pads);
            row.set_main_cue(mainCueMs * 44.1);
            rowId = row.id();
        }
        // As the player's analysis leaves it: at its default place, not
        // marked as adjusted (libdjinterop marks every main cue it sets).
        {
            auto performance = djinterop::engine::v3::engine_library::load(a.engineUtf8()).performance_data();
            auto quickCues = performance.get_quick_cues(rowId);
            quickCues.is_main_cue_adjusted = !untouched;
            performance.set_quick_cues(rowId, quickCues);
        }
        if (wal) {
            require(testing::sqlExec(pathToUtf8(aDatabase2 / "m.db"), "PRAGMA journal_mode=WAL;")
                        && besideMDb().empty(),
                    name + ": A's m.db is in write-ahead-log mode, nothing beside it");
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
        const domain::Track onAEngine = *byPlace(readBack(a).engine, a.root).at(key(first)).front();
        require(onAEngine.cues.size() == 1 && onAEngine.cues.front().kind == domain::CuePoint::Kind::Memory
                    && std::fabs(onAEngine.cues.front().positionMs - mainCueMs) < 100.0
                    && !domain::anyCueAtAGuess(onAEngine.cues),
                name + ": A's Engine row holds only its main cue, placed for sure (" + std::to_string(onAEngine.cues.size())
                    + " cue(s))");
        const PreparedPlaylistExport ready = staged();
        if (wal) {
            expect(besideMDb().empty(), name + ": nothing beside A's m.db after preparing: " + besideMDb());
        }
        // (Case 32's other tracks still have Engine cues at a guess.)
        expect(std::none_of(ready.warnings.begin(), ready.warnings.end(),
                            [&](const std::string &text) {
                                return text.find("only Engine DJ has for") != std::string::npos
                                       && text.find("\"" + cued.title + "\"") != std::string::npos;
                            }),
               name + ": nothing of the track is said to stay behind");
        const auto done = saveOnB(ready);
        expect(done.error.isEmpty() && done.skippedIds.isEmpty(), name + ": it saves: " + done.error.toStdString());
        if (wal) {
            expect(besideMDb().empty(), name + ": nothing beside A's m.db after saving: " + besideMDb());
            require(testing::sqlExec(pathToUtf8(aDatabase2 / "m.db"), "PRAGMA journal_mode=DELETE;"),
                    name + ": A's m.db back out of write-ahead-log mode");
        }
        // A's rekordbox cues in every library of B; Engine's own taken, in
        // Engine DJ (below).
        if (!expectEngines) {
            expectAsOnA(first, name);
        }
        // Named: byPlace() keeps pointers into what it is given.
        const Libraries onB = readBack(b);
        const auto onBEngine = byPlace(onB.engine, b.root);
        const auto row = onBEngine.find(key(first));
        const auto closeBy = [&](const std::vector<domain::CuePoint> &cues) {
            return std::any_of(cues.begin(), cues.end(),
                               [&](const domain::CuePoint &cue) { return std::fabs(cue.positionMs - onAEngine.cues.front().positionMs) < 5.0; });
        };
        const std::string log = testing::fileBytes(infrastructure::paths::stickOperationLog(b.root));
        const auto namesLibrary = [&](const char *format) {
            const std::string named = "Engine's cues from " + domain::catalogDisplayName(format) + " (";
            const auto line = log.find(named);
            const std::size_t lineStart = line == std::string::npos ? 0 : log.rfind('\n', line) + 1;
            return line != std::string::npos
                   && log.substr(lineStart, line - lineStart).find(pathToUtf8(pathFromUtf8(first).filename())) != std::string::npos;
        };
        if (!expectEngines) {
            expect(row != onBEngine.end() && (!closeBy(row->second.front()->cues) || closeBy(cued.cues)),
                   name + ": B's Engine row has no cue where A's main cue was");
            expect(namesLibrary("rekordbox"), name + ": B's log names rekordbox as where Engine's cues came from");
        } else {
            expect(row != onBEngine.end() && closeBy(row->second.front()->cues),
                   name + ": B's Engine row has the main cue A's was set to");
            expect(namesLibrary("engine"), name + ": B's log names Engine DJ as where Engine's cues came from");
        }
    };
    mainCueAlone("33", 1400.0, true, false);
    std::cout << "case 33 (Engine's untouched main cue alone, 1.4 s in: rekordbox's hot cues instead) done\n";
    mainCueAlone("34", 8000.0, false, true);
    std::cout << "case 34 (Engine's main cue set by hand at 8 s: Engine's cues go along) done\n";
    mainCueAlone("35", 500.0, false, false);
    std::cout << "case 35 (Engine's main cue set by hand at 500 ms: junk to its writer, rekordbox's hot cues) done\n";
    domain::MatchingPolicy::set(domain::MatchingPolicy::DefaultExactMatchSeconds,
                                domain::MatchingPolicy::DefaultCompareAudioSeconds, false);
    mainCueAlone("36", 500.0, false, true);
    domain::MatchingPolicy::reset();
    std::cout << "case 36 (the same with \"Ignore cues at 0:00\" off: Engine's main cue goes along) done\n";
    mainCueAlone("37", 1400.0, true, false, true);
    std::cout << "case 37 (A's m.db in write-ahead-log mode: nothing left beside it) done\n";

    // 38. A track neither rekordbox library of A has a cover for, while its
    //     Engine row links to one (#644). A link to another stick: the picture
    //     A has under that number is not the song's, and does not go along.
    //     Nor does one to A itself, which may be of an older export; with a
    //     row of OneLibrary's that names the picture, it does.
    {
        const domain::Track song = *byPlace(readBack(a).rekordbox, a.root).at(key(first)).front();
        require(clearPdbCover(a.pioneer / "rekordbox" / "export.pdb", std::stoul(song.sourceId)),
                "38: the track's row in A's export.pdb");
        {
            const domain::Track one = *byPlace(readBack(a).oneLibrary, a.root).at(key(first)).front();
            const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(a.pioneer));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
            conn.exec("UPDATE content SET image_id = NULL WHERE content_id = " + one.sourceId);
        }
        const fs::path picture = a.pioneer / "Artwork" / "00001" / "a644.jpg";
        fs::create_directories(picture.parent_path());
        std::ofstream(picture, std::ios::binary) << "another song's";
        const std::string engineId = byPlace(readBack(a).engine, a.root).at(key(first)).front()->sourceId;
        bool namedByOneLibrary = false;
        const auto takesThePicture = [&](const std::string &place) {
            bareAgain();
            const std::string db = pathToUtf8(a.engine / "Database2" / "m.db");
            require(testing::sqlExec(db, "INSERT OR REPLACE INTO AlbumArt (id, hash) VALUES (90644, 'image://fileart/" + place
                                             + "/PIONEER/Artwork/00001/a644.jpg'); UPDATE Track SET albumArtId = 90644 WHERE id = "
                                             + engineId + ";"),
                    "38: the Engine row's link");
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(a.root));
            const Libraries onA = readBack(a);
            require(byPlace(onA.rekordbox, a.root).at(key(first)).front()->artworkPath.empty()
                        && byPlace(onA.oneLibrary, a.root).at(key(first)).front()->artworkPath.empty() != namedByOneLibrary,
                    "38: neither rekordbox library has a cover for it, or OneLibrary alone");
            bool taken = false;
            PlaylistExportRequest request = requestFor(a, b, playlist, probe, tags);
            request.pictureReader = [&](const std::string &file) {
                taken = taken || key(file) == key(pathToUtf8(picture));
                return std::optional<CoverPictures>();
            };
            PreparedPlaylistExport ready = prepare(request, b);
            for (const auto &row : ready.rows) {
                if (row.status == PlaylistExportRow::Status::Unsure) {
                    request.choices.unsure[row.sourceFile] = "copy";
                }
            }
            ready = prepare(request, b);
            require(ready.refusal.empty() && ready.staged, "38: the export is staged: " + ready.refusal);
            const auto done = saveOnB(ready);
            expect(done.error.isEmpty(), "38: it saves: " + done.error.toStdString());
            return taken;
        };
        expect(!takesThePicture("/media/ANOTHER"), "38: the picture of another song goes along");
        expect(!takesThePicture("E:"), "38: nor does a link with a drive letter say it is the song's");
        const std::string own = "/media/" + pathToUtf8(a.root.filename());
        expect(!takesThePicture(own), "38: A's own goes along by its number alone");
        {
            const domain::Track one = *byPlace(readBack(a).oneLibrary, a.root).at(key(first)).front();
            const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(a.pioneer));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb conn(lib, db, /*readOnly=*/false);
            conn.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
            conn.exec("INSERT INTO image (image_id, path) VALUES (90644, '/PIONEER/Artwork/00001/a644.jpg')");
            conn.exec("UPDATE content SET image_id = 90644 WHERE content_id = " + one.sourceId);
        }
        namedByOneLibrary = true;
        expect(takesThePicture(own), "38: the one OneLibrary names stays behind");
    }
    std::cout << "case 38 (Engine's cover link to another stick: its number's picture on A stays behind) done\n";

    if (failures > 0) {
        std::cerr << failures << " check(s) of cases 19 to 38 failed\n";
        return 1;
    }
    return 0;
}
