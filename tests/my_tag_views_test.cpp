// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// "My Tags" in Browse's list (#369) of three real exports, as exportExt.pdb
// and as exportLibrary.db have them: every tag in rekordbox's order, its
// tracks, and none of it where exportExt.pdb is missing or does not read.
// What the exports hold is in tests/fixtures/mytags/README.md; each is copied
// before it is opened.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "gui/track_views.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using gui::TrackView;
using gui::TrackViews;

namespace
{

int failures = 0;

void same(const std::string &got, const std::string &wanted, const std::string &what)
{
    if (got != wanted) {
        ++failures;
        std::cerr << "FAIL " << what << "\n  got    " << got << "\n  wanted " << wanted << "\n";
    }
}

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL " << what << "\n";
    }
}

// The tags that have tracks, in the list's order: "Name: id id; Name: id".
std::string used(const TrackViews &views)
{
    std::string text;
    for (const TrackView &row : views.all()) {
        if (!row.combines || row.count == 0) {
            continue;
        }
        std::vector<std::string> ids = row.tracks;
        std::sort(ids.begin(), ids.end());
        text += (text.empty() ? "" : "; ") + row.name.toStdString() + ":";
        for (const std::string &id : ids) {
            text += " " + id;
        }
    }
    return text;
}

std::string inOrder(const TrackViews &views)
{
    std::string text;
    for (const TrackView &row : views.all()) {
        if (row.combines) {
            text += (text.empty() ? "" : "|") + row.name.toStdString();
        }
    }
    return text;
}

void looksAsExported(const std::vector<domain::Track> &tracks, int number, const std::string &what)
{
    static const std::map<int, std::string> expected = {
        {1, "Ta18x: 1 2; Tag 015: 3; Ta09x: 1"},
        {2, "Ta18x: 1 2; Ta09x: 1"},
        {3, "Ta18x: 1 2; Tag 009: 1 2"},
    };
    const TrackViews views = gui::makeTrackViews(tracks);
    same(used(views), expected.at(number), what + ": the tracks of each tag");
    const TrackView *top = views.find(gui::myTagsKey());
    check(top != nullptr && top->count == 27, what + ": 27 tags");
    int categories = 0;
    int tags = 0;
    std::string wanted;
    for (const TrackView &row : views.all()) {
        categories += row.folder && row.depth == 1 ? 1 : 0;
        tags += row.combines ? 1 : 0;
    }
    check(categories == 4 && tags == 27, what + ": 4 categories, and the tags no track has too");
    for (const auto &tag : tracks.front().myTags.vocabulary->tags) {
        wanted += (wanted.empty() ? "" : "|") + tag.name;
    }
    const std::string order = inOrder(views);
    same(order, wanted, what + ": in rekordbox's order");
    // The two that swapped places in the third export.
    check((order.find("Ta18x") < order.find("Tag 015")) == (number != 3), what + ": the order is the export's own");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: my_tag_views_test <tests/fixtures/mytags>\n";
        return 2;
    }
    const fs::path fixtures = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "seabass_my_tag_views_test";
    fs::remove_all(scratch);
    const auto stickWith = [&](const std::string &name, int number) {
        const fs::path pioneer = scratch / name / "PIONEER";
        fs::create_directories(pioneer.parent_path());
        fs::copy(fixtures / ("export" + std::to_string(number)) / "PIONEER", pioneer, fs::copy_options::recursive);
        return pioneer;
    };
    const auto rekordbox = [](const fs::path &pioneer) {
        return infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks();
    };
    for (int number = 1; number <= 3; ++number) {
        const std::string name = "export" + std::to_string(number);
        const fs::path pioneer = stickWith(name, number);
        looksAsExported(rekordbox(pioneer), number, name + " export.pdb");
        looksAsExported(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(pioneer), infrastructure::ReadFor::Writing)
                            .readTracks(),
                        number, name + " exportLibrary.db");
    }

    const fs::path missing = stickWith("missing", 1);
    fs::remove(missing / "rekordbox" / "exportExt.pdb");
    const auto without = rekordbox(missing);
    check(without.size() == 3 && gui::makeTrackViews(without).find(gui::myTagsKey()) == nullptr,
          "no exportExt.pdb: the tracks, and no My Tags");

    const fs::path damaged = stickWith("damaged", 1);
    {
        std::ofstream cut(damaged / "rekordbox" / "exportExt.pdb", std::ios::binary | std::ios::trunc);
        cut << "not a database";
    }
    const auto unread = rekordbox(damaged);
    check(unread.size() == 3 && gui::makeTrackViews(unread).find(gui::myTagsKey()) == nullptr,
          "a damaged one: the tracks, and no My Tags");
    check(std::all_of(unread.begin(), unread.end(), [](const domain::Track &track) { return track.myTags.unread(); }),
          "each track says its tags were not read");
    fs::remove_all(scratch);
    if (failures == 0) {
        std::cout << "all OK\n";
    }
    return failures == 0 ? 0 : 1;
}
