// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Two audio files on a scratch stick whose names Seabass's path key takes
// for one (#473): "<stem>é.mp3" with the accent in one code point, and in
// two. ext4, exFAT and FAT32 keep both side by side; letter case would not
// do, since exFAT and FAT32 fold it. Rows for them go into any library by
// their exact path.

// Before the others: its SQLCipher names clash with <sqlite3.h>.
#include "onelibrary_rows_fixture.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <QString>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "engine_change_fixture.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::testing
{

inline void requireTwin(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

// The two paths, from the stick's root.
struct TwinFiles
{
    std::string composed;
    std::string decomposed;
};

// Makes both files. Nothing on a disk that takes the two names for one, as
// macOS does: the fault cannot happen there.
inline std::optional<TwinFiles> makeTwinFiles(const std::filesystem::path &root, const std::string &stem)
{
    const TwinFiles twins{"Contents/Twins/" + stem + "\xC3\xA9.mp3", "Contents/Twins/" + stem + "e\xCC\x81.mp3"};
    std::filesystem::create_directories(root / "Contents" / "Twins");
    std::ofstream(root / pathFromUtf8(twins.composed), std::ios::binary) << "the composed one";
    if (std::filesystem::exists(root / pathFromUtf8(twins.decomposed))) {
        std::cout << "SKIPPED on a disk that takes both forms of an accent for one name: " << stem << std::endl;
        return std::nullopt;
    }
    std::ofstream(root / pathFromUtf8(twins.decomposed), std::ios::binary) << "the decomposed one";
    return twins;
}

// A rekordbox row for `relative`, which holds one é in either form, and
// in the top-level playlist `playlist` when one is named. The writer takes
// no second path of one key and writes no accents in place, so the row is
// made with è and its accent changed in the file.
inline void plantRekordboxRow(const EngineChangeStick &stick, const std::string &relative, const std::string &title,
                              const std::string &playlist = {})
{
    const std::string exportPdb = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");
    std::string standIn = relative;
    for (const auto &[is, becomes] : {std::pair<std::string, std::string>{"\xC3\xA9", "\xC3\xA8"}, {"\xCC\x81", "\xCC\x80"}}) {
        if (const auto at = standIn.find(is); at != std::string::npos) {
            standIn.replace(at, is.size(), becomes);
        }
    }
    requireTwin(standIn != relative, "an accent in " + relative);
    {
        infrastructure::rekordbox::PdbRowWriter pdb(exportPdb);
        infrastructure::rekordbox::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/" + standIn;
        row.title = title;
        row.date = "2026-12-25";
        const std::uint32_t id = pdb.addTrack(row);
        if (!playlist.empty()) {
            pdb.appendPlaylistEntries(pdb.createPlaylist(0, playlist, false), {id});
        }
        requireTwin(pdb.commit(), "export.pdb is written: " + pdb.commitRefusal());
    }
    // As the file holds it: two bytes a letter, the lower first.
    const auto stored = [](const std::string &path) {
        std::string bytes;
        for (const QChar unit : QString::fromStdString(path.substr(path.rfind('/') + 1))) {
            bytes.push_back(static_cast<char>(unit.unicode() & 0xFF));
            bytes.push_back(static_cast<char>(unit.unicode() >> 8));
        }
        return bytes;
    };
    const std::string from = stored(standIn);
    const std::string to = stored(relative);
    requireTwin(from.size() == to.size(), "a stand-in as long as " + relative);
    std::ifstream in(pathFromUtf8(exportPdb), std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    in.close();
    int changed = 0;
    for (auto at = bytes.find(from); at != std::string::npos; at = bytes.find(from, at + to.size())) {
        bytes.replace(at, to.size(), to);
        ++changed;
    }
    requireTwin(changed >= 2, "the stand-in's name and path are in export.pdb");
    std::ofstream(pathFromUtf8(exportPdb), std::ios::binary | std::ios::trunc) << bytes;
}

// The same in OneLibrary, a copy of some row of the stick's.
inline void plantOneLibraryRow(const EngineChangeStick &stick, const std::string &relative, const std::string &title)
{
    const std::string root = pathToUtf8(stick.root);
    const auto rows = infrastructure::onelibrary::OneLibraryReader(root + "/PIONEER", infrastructure::ReadFor::Writing).readTracks();
    requireTwin(!rows.empty(), "OneLibrary has a row to copy");
    const std::string id = copyOneLibraryRow(root, rows.front().sourceId);
    execOnOneLibrary(root, "UPDATE content SET path = '/" + relative + "', fileName = '" + relative.substr(relative.rfind('/') + 1)
                               + "', title = '" + title + "' WHERE content_id = " + id);
}

// The same in Engine, in the root playlist `playlist` when one is named.
inline void plantEngineRowFor(const EngineChangeStick &stick, const std::string &relative, const std::string &title,
                              const std::string &playlist = {})
{
    std::int64_t id = 0;
    {
        auto db = djinterop::engine::load_database(stick.engineUtf8());
        djinterop::track_snapshot row;
        row.relative_path = "../Contents/Placeholder/" + std::to_string(db.tracks().size()) + ".mp3";
        row.title = title;
        auto track = db.create_track(row);
        id = track.id();
        if (!playlist.empty()) {
            auto list = db.root_playlist_by_name(playlist);
            (list ? *list : db.create_root_playlist(playlist)).add_track_back(track);
        }
    }
    requireTwin(sqlExec(stick.db, "UPDATE Track SET path = '../" + relative + "' WHERE id = " + std::to_string(id)),
                "Engine's row for " + relative);
}

// Every row of every library on the stick: "<library> <title> <path>", as
// often as it is listed.
inline std::multiset<std::string> rowsOnStick(const EngineChangeStick &stick)
{
    gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    const gui::StickCatalogRead read =
        gui::readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
    requireTwin(read.failed.empty() && read.catalogs.rekordbox && read.catalogs.oneLibrary && read.catalogs.engine,
                "all three libraries read");
    std::multiset<std::string> rows;
    for (const auto &[library, tracks] : {std::pair{"rekordbox", &*read.catalogs.rekordbox},
                                          {"onelibrary", &*read.catalogs.oneLibrary},
                                          {"engine", &*read.catalogs.engine}}) {
        for (const domain::Track &row : *tracks) {
            rows.insert(std::string(library) + " " + row.title + " " + row.filePath);
        }
    }
    return rows;
}

// `rows` without those of the title `title`.
inline std::multiset<std::string> withoutTitle(std::multiset<std::string> rows, const std::string &title)
{
    std::erase_if(rows, [&](const std::string &row) { return row.find(" " + title + " ") != std::string::npos; });
    return rows;
}

}  // namespace seabass::testing
