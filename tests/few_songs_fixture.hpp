// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// tests/fixtures/anonymized_library with a part of its songs.
//
// It has more than a thousand songs in each library, and most tests are about
// two or three of them, yet every save, every look back and every comparison
// reads all: nearly all the time of the slowest tests. For a case about a
// whole library, its size, the pages of export.pdb or a limit, take the
// fixture itself.

#include <QStringList>

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

namespace seabass::testing
{

// A folder like the fixture's, "rekordbox" and "engine" in it, with every
// `nth` song, in the order of their files' names: one that Engine DJ and
// rekordbox have in two places stays in both. The others are deleted as Browse
// deletes a track: out of every library and playlist, analysis files too. Made
// once in a test program: every stick of it is a copy of this. The folders
// beside the fixture are not beside this one. `inNoPlaylist`: so many more
// that both rekordbox libraries have, Engine DJ has not and no playlist holds;
// there are few of those.
inline std::filesystem::path fewSongsFixture(const std::filesystem::path &fixture, std::size_t nth = 15, std::size_t inNoPlaylist = 0)
{
    namespace fs = std::filesystem;
    const auto must = [](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL: a fixture with a few songs: " << what << "\n";
            std::exit(1);
        }
    };
    const EngineChangeStick stick = makeEngineChangeStick(fixture, "few_songs_fixture");
    const auto rowsByFile = [&stick] {
        std::map<std::string, std::vector<domain::Track>> rows;
        for (const auto &library : {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(),
                                    infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
                                    infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()}) {
            for (const domain::Track &track : library) {
                if (!track.filePath.empty() && track.streamingSource.empty()) {
                    rows[application::normalizedPathKey(track.filePath)].push_back(track);
                }
            }
        }
        return rows;
    };
    const auto all = rowsByFile();
    const auto nameOf = [](const std::string &key) { return key.substr(key.rfind('/') + 1); };
    std::set<std::string> names;
    for (const auto &[key, rows] : all) {
        names.insert(nameOf(key));
    }
    std::set<std::string> kept;
    std::size_t at = 0;
    for (const std::string &name : names) {
        if (at++ % nth == 0) {
            kept.insert(name);
        }
    }
    for (const auto &[key, rows] : all) {
        std::set<std::string> having;
        bool listed = false;
        for (const domain::Track &row : rows) {
            having.insert(row.format);
            listed = listed || !row.playlists.empty();
        }
        if (inNoPlaylist > 0 && !listed && having == std::set<std::string>{"onelibrary", "rekordbox"}) {
            kept.insert(nameOf(key));
            --inNoPlaylist;
        }
    }
    std::vector<std::shared_ptr<gui::PendingChange>> deletes;
    for (const auto &[key, rows] : all) {
        if (kept.contains(nameOf(key))) {
            continue;
        }
        gui::DeleteTracksChange::Entry entry{rows.front().filePath, rows.front().title, rows.front().artist, rows, {}, {}};
        std::set<std::string> playlists;
        std::set<std::string> having;
        for (const domain::Track &row : rows) {
            having.insert(row.format);
            for (const auto &membership : row.playlists) {
                playlists.insert(membership.name);
            }
        }
        for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
            if (!having.contains(format)) {
                domain::Track row;
                row.format = format;
                row.filePath = entry.filePath;
                entry.rows.push_back(row);
                entry.standIns.push_back(format);
            }
        }
        deletes.push_back(gui::DeleteTracksChange::forTrack(stick.pioneerPath(), stick.enginePath(), std::move(entry), std::move(playlists)));
    }
    const gui::SaveLoopResult saved = saveChanges(deletes, stick.pioneerPath(), stick.enginePath());
    must(saved.error.isEmpty() && saved.skippedIds.isEmpty(), "the others are deleted: " + saved.error.toStdString());
    const std::size_t left = rowsByFile().size();
    must(left == all.size() - deletes.size() && left > 20,
         std::to_string(left) + " songs are left of " + std::to_string(all.size()));

    // The save left Engine's import counter level with export.pdb: as far
    // behind it as in the fixture again.
    const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(stick.engine), pathToUtf8(stick.pioneer));
    must(state.error.empty() && state.librarySequence >= 15132, "its import state is read " + state.error);
    std::string error;
    must(infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(stick.engine), state.librarySequence - (15132 - 14204), &error),
         "its import counter is put back " + error);

    const fs::path made = stick.root / "fixture";
    fs::create_directories(made);
    fs::rename(stick.pioneer, made / "rekordbox");
    fs::rename(stick.engine, made / "engine");
    return made;
}

}  // namespace seabass::testing
