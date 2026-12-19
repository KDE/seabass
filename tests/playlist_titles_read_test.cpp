// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every playlist read from a stick comes with its titles, in all three
// libraries (#324). domain::PlaylistChoice counts on it: it takes a row
// without titles for the playlist that was asked for, and one that only
// happened to read the same would be analysed or restored with it.

#include <cassert>
#include <filesystem>
#include <iostream>
#include <string>

#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;

namespace
{

void check(const char *library, const std::vector<domain::Track> &tracks)
{
    int memberships = 0;
    int untitled = 0;
    int inFolders = 0;
    for (const auto &track : tracks) {
        for (const auto &membership : track.playlists) {
            ++memberships;
            untitled += membership.titles.empty() ? 1 : 0;
            inFolders += membership.titles.size() > 1 ? 1 : 0;
            std::string joined;
            for (const auto &title : membership.titles) {
                joined += (joined.empty() ? "" : "/") + title;
            }
            assert(joined == membership.name);
        }
    }
    std::cout << library << ": " << memberships << " memberships, " << inFolders << " in folders, " << untitled
              << " without titles\n";
    assert(memberships > 0 && untitled == 0);
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_playlist_titles_read_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const fs::path fixture = pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library";
    fs::copy(fixture / "rekordbox", scratch / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", scratch / "Engine Library", fs::copy_options::recursive);

    const std::string pioneer = pathToUtf8(scratch / "PIONEER");
    check("rekordbox", infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll());
    check("OneLibrary", infrastructure::onelibrary::OneLibraryReader(pioneer).readAll());
    check("Engine", infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(scratch / "Engine Library")).readAll());
    fs::remove_all(scratch);
    return 0;
}
