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
// 6.-8. A's analysis naming another file, part of B unread, A's libraries
//    holding other tracks: each said in the overview. The library the
//    playlist was picked in is the one exported.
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
#include "domain/imported_track.hpp"
#include "domain/playlist_tracks_deletion.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/playlist_export_prepare.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "engine_change_fixture.hpp"
#include "nothing_else_running.hpp"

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

PreparedPlaylistExport prepare(const PlaylistExportRequest &request, const testing::EngineChangeStick &b)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
    return preparePlaylistExport(request, application::CancellationToken::none());
}

std::uint32_t bigEndian32(const std::string &bytes, size_t at)
{
    std::uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
    }
    return value;
}

std::string fileBytes(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The place an analysis file's PPTH names, trailing spaces taken off;
// empty when it has none. The anonymized places are ASCII.
std::string analysisPlace(const std::string &bytes)
{
    const size_t at = bytes.find("PPTH");
    if (at == std::string::npos || bytes.size() < at + 16) {
        return {};
    }
    const std::uint32_t header = bigEndian32(bytes, at + 4);
    const std::uint32_t length = bigEndian32(bytes, at + 12);
    if (bytes.size() < at + header + length) {
        return {};
    }
    std::string place;
    for (size_t i = 0; i + 1 < length; i += 2) {
        const unsigned char high = static_cast<unsigned char>(bytes[at + header + i]);
        const unsigned char low = static_cast<unsigned char>(bytes[at + header + i + 1]);
        if (high == 0 && low != 0) {
            place += static_cast<char>(low);
        }
    }
    while (!place.empty() && place.back() == ' ') {
        place.pop_back();
    }
    return place;
}

// Every analysis file beside `analysisFile` (its .DAT, .EXT, .2EX, named
// from the stick's root) names
// `place` ("/Contents/x.mp3"): the anonymized fixture has a few whose
// files name other tracks, which the import rightly refuses to copy.
bool analysisFilesName(const fs::path &root, const std::string &analysisFile, const std::string &place)
{
    const fs::path dir = (root / pathFromUtf8(analysisFile).relative_path()).parent_path();
    if (!fs::is_directory(dir)) {
        return false;
    }
    for (const auto &entry : fs::directory_iterator(dir)) {
        if (entry.is_regular_file() && analysisPlace(fileBytes(entry.path())) != place) {
            return false;
        }
    }
    return true;
}

// The anonymized fixture pads each analysis file's path (PPTH) with
// spaces to the original's length, which no stick has: rekordbox ends the
// place with a zero, and a file may carry more zeros after it. The import
// copies only analysis files that name the track's place, and takes zeros
// after the name for padding. This turns the spaces after the place in A's
// copy of the files of `places` into zeros, every length as the fixture
// has it, so the export runs on the fixture's own sections, padded as a
// stick's can be.
void zeroPadAnalysisPaths(const fs::path &pioneer, const std::set<std::string> &places)
{
    std::vector<fs::path> files;
    for (const auto &entry : fs::recursive_directory_iterator(pioneer / "USBANLZ")) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    for (const fs::path &file : files) {
        std::string bytes = fileBytes(file);
        const std::string place = analysisPlace(bytes);
        if (place.empty() || places.count(place.substr(1)) == 0) {
            continue;
        }
        const size_t at = bytes.find("PPTH");
        const size_t start = at + bigEndian32(bytes, at + 4);
        const size_t length = bigEndian32(bytes, at + 12);
        bool changed = false;
        for (size_t i = start + place.size() * 2; i + 1 < start + length; i += 2) {
            if (bytes[i] == '\0' && bytes[i + 1] == ' ') {
                bytes[i + 1] = '\0';
                changed = true;
            }
        }
        if (!changed) {
            continue;
        }
        // A new file put in its place: the stick's analysis files are hard
        // links to the committed fixture's (fixture_copy.hpp), which must
        // stay as they are.
        const fs::path rewritten = fs::path(file).concat(".zeropadded");
        std::ofstream(rewritten, std::ios::binary | std::ios::trunc) << bytes;
        fs::rename(rewritten, file);
    }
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
    const testing::EngineChangeStick a = testing::makeEngineChangeStick(fixture, "playlist_export_a");
    const testing::EngineChangeStick b = testing::makeEngineChangeStick(fixture, "playlist_export_b");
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
                                         analysisFilesName(a.root, track.analysisFile, "/" + place);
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

    zeroPadAnalysisPaths(a.pioneer, std::set<std::string>(placesInOrder.begin(), placesInOrder.end()));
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

    // B without any of the four tracks, then with the seed's two in all
    // three libraries.
    {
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

    // 6. A track whose .DAT on A names another file: it is not copied,
    //    and the row says why, before anything is saved.
    {
        const std::string going = plan.going.front().filePath;
        const auto rowsOfA = byPlace(onABefore.rekordbox, a.root);
        const domain::Track &ra = *rowsOfA.at(key(placeOf(going, a.root))).front();
        const fs::path dat = fs::path(a.root / pathFromUtf8(ra.analysisFile).relative_path()).replace_extension(".DAT");
        const std::string original = fileBytes(dat);
        std::string bytes = original;
        const size_t at = bytes.find("PPTH");
        require(at != std::string::npos, "A's .DAT has a path");
        // The first letter after the leading slash, another one.
        const size_t letter = at + bigEndian32(bytes, at + 4) + 3;
        require(letter < bytes.size(), "A's .DAT path has a letter");
        bytes[letter] = bytes[letter] == 'X' ? 'Y' : 'X';
        // New files put in place: A's analysis files are hard links to
        // the committed fixture's.
        const auto putInPlace = [&](const std::string &content) {
            const fs::path rewritten = fs::path(dat).concat(".rewritten");
            std::ofstream(rewritten, std::ios::binary | std::ios::trunc) << content;
            fs::rename(rewritten, dat);
        };
        putInPlace(bytes);

        PlaylistExportRequest foreign = requestFor(a, b, playlist, probe, tags);
        PreparedPlaylistExport asked = prepare(foreign, b);
        copyTheUnsure(foreign, asked, goingPlaces, static_cast<int>(plan.staying.size()), 0);
        const auto row = std::find_if(asked.rows.begin(), asked.rows.end(),
                                      [&](const PlaylistExportRow &one) { return key(one.sourceFile) == key(going); });
        require(row != asked.rows.end() && row->status == PlaylistExportRow::Status::LeftOut
                    && row->reason.find("analysis file") != std::string::npos,
                "the track whose analysis names another file is left out, and says so");
        require(asked.leftOut == 1 && asked.toCopy == static_cast<int>(plan.going.size()) - 1,
                "the other copies go ahead");
        putInPlace(original);
    }
    std::cout << "case 6 (A's analysis file naming another file: left out with the reason) OK\n";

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
    //     playlist read meets it. Put back after.
    {
        PlaylistExportRequest request = requestFor(a, b, seed, probe, tags);
        PreparedPlaylistExport warm = prepare(request, b);
        require(warm.refusal.empty(), "B reads at first: " + warm.refusal);
        const fs::path db = b.engine / "Database2" / "m.db";
        const fs::path away = b.engine / "Database2" / "m.db away";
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

    return 0;
}
