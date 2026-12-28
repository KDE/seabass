// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What My Tags mean once they are read (#369): "not carried", "unread" and
// "none" stay three things, a tag is matched by its id where both files know
// it and by category and name where they do not, and a file's folded track
// never says "no tags" where its catalogs disagree.
#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/my_tags.hpp"
#include "domain/track.hpp"

using namespace seabass;
using domain::MyTagCatalog;
using domain::MyTags;

namespace
{

using Rows = std::vector<MyTagCatalog::Row>;
using Links = std::vector<MyTagCatalog::Link>;

const Rows kRows = {
    {900, false, 2, 0, "Piano"},  // before its category, as rekordbox may write it
    {2, true, 0, 1, "Components"},
    {701, false, 1, 1, "House"},
    {1, true, 0, 0, "Genre"},
    {702, false, 1, 0, "Techno"},
};

MyTagCatalog catalog(const Rows &rows, const Links &links, std::size_t lost = 0)
{
    return MyTagCatalog(rows, lost, links, [](std::uint32_t id) { return id >= 1 && id <= 9; });
}

std::vector<std::uint32_t> idsOf(const MyTags &tags)
{
    std::vector<std::uint32_t> ids;
    for (const auto &tag : tags.tags) {
        ids.push_back(tag.id);
    }
    return ids;
}

using Ids = std::vector<std::uint32_t>;

void states()
{
    const domain::Track fresh;
    assert(!fresh.myTags.read() && !fresh.myTags.unread() && !fresh.myTags.none() && "nobody read them: not none");
    assert(MyTagCatalog().of(1).state == MyTags::State::NotCarried);
    const MyTags unread = MyTagCatalog::unreadable("why").of(1);
    assert(unread.unread() && !unread.none());
    const auto read = catalog(kRows, {{1, 701}});
    assert(read.of(1).read() && !read.of(1).none());
    assert(read.of(2).none());
    assert(read.notes().empty());
    std::cout << "states OK\n";
}

void order()
{
    const auto c = catalog(kRows, {{1, 900}, {1, 701}, {1, 702}, {1, 701}});
    assert((idsOf(c.of(1)) == Ids{702, 701, 900}) && "by category, then position, each once");
    assert(c.of(1).tags[1].category == "Genre" && c.of(1).tags[1].name == "House" && c.of(1).tags[1].categoryId == 1);
    const auto &vocabulary = *c.vocabulary();
    assert(vocabulary.complete && vocabulary.tags.size() == 3 && vocabulary.categories.size() == 2);
    assert(vocabulary.categories[0].name == "Genre" && vocabulary.categories[1].name == "Components");
    std::cout << "order OK\n";
}

void dangling()
{
    const auto c = catalog(kRows, {{1, 701}, {1, 555}, {2, 702}, {77, 701}});
    assert(c.of(1).unread() && (idsOf(c.of(1)) == Ids{701}) && "one tag is not in the list: not the whole set");
    assert(c.of(2).read() && (idsOf(c.of(2)) == Ids{702}));
    assert(c.of(3).none() && "a track the damage does not touch");
    assert(c.vocabulary()->complete && "no row of the list was lost");
    assert(c.notes().size() == 2);
    assert(c.notes()[0].find("track id 1") != std::string::npos);
    assert(c.notes()[1].find("track id 77") != std::string::npos);

    // A category is no tag.
    assert(catalog(kRows, {{1, 2}}).of(1).unread());

    // Rows that name no tag anybody could be shown: without a name, without
    // their category, or two of one id that differ.
    const Rows twoOfOneId = {{1, true, 0, 0, "Genre"}, {5, false, 1, 0, "A"}, {5, false, 1, 1, "B"}};
    for (const Rows &rows : {Rows{{1, true, 0, 0, "Genre"}, {5, false, 1, 0, " "}}, Rows{{5, false, 1, 0, "House"}},
                             Rows{{1, true, 0, 0, ""}, {5, false, 1, 0, "House"}}, twoOfOneId}) {
        const auto lost = catalog(rows, {{1, 5}});
        assert(lost.of(1).unread() && lost.of(1).tags.empty());
        assert(lost.of(2).none());
        assert(!lost.vocabulary()->complete);
        assert(lost.vocabulary()->find(5) == nullptr);
    }
    assert(!catalog(kRows, {}, 1).vocabulary()->complete && "a row that did not read may be a tag");
    std::cout << "dangling OK\n";
}

void matching()
{
    // The same ids in both: a name one file has not caught up with is still
    // the same tag, and two tags that swapped names are not.
    const Rows renamed = {{1, true, 0, 0, "Genre"}, {701, false, 1, 0, "Deep House"}, {702, false, 1, 1, "House"}};
    const auto a = catalog(kRows, {{1, 701}});
    assert(domain::sameMyTags(a.of(1), catalog(renamed, {{1, 701}}).of(1)));
    assert(!domain::sameMyTags(a.of(1), catalog(renamed, {{1, 702}}).of(1)) && "id 702 is called House, but it is Techno");

    // Other ids: by category and name.
    const Rows otherIds = {
        {1, true, 0, 0, "Genre"}, {2, true, 0, 1, "Components"}, {31, false, 1, 0, "House"}, {32, false, 2, 0, "House"}};
    assert(domain::sameMyTags(a.of(1), catalog(otherIds, {{1, 31}}).of(1)));
    assert(!domain::sameMyTags(a.of(1), catalog(otherIds, {{1, 32}}).of(1)) && "the same name in another category");
    assert(!domain::sameMyTags(a.of(1), catalog(otherIds, {{1, 31}, {1, 32}}).of(1)));
    assert(!domain::sameMyTags(a.of(1), a.of(2)));

    // Unread is never the same as anything, itself included.
    const MyTags unread = MyTagCatalog::unreadable("why").of(1);
    assert(!domain::sameMyTags(unread, unread));
    std::cout << "matching OK\n";
}

domain::Track row(const std::string &format, const std::string &id, MyTags tags)
{
    domain::Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = "/stick/Contents/a.mp3";
    t.title = "A";
    t.myTags = std::move(tags);
    return t;
}

domain::Track folded(const std::vector<domain::Track> &rows)
{
    const auto files = application::collapseCatalogRows(rows);
    assert(files.size() == 1 && files[0].catalogRows.size() == rows.size());
    return files[0];
}

void folding()
{
    const auto c = catalog(kRows, {{1, 701}, {2, 702}});
    const MyTags none = c.of(3);

    // Engine carries none, and says nothing against what rekordbox has.
    for (const bool engineFirst : {false, true}) {
        std::vector<domain::Track> rows = {row("rekordbox", "1", c.of(1)), row("onelibrary", "1", c.of(1))};
        rows.insert(engineFirst ? rows.begin() : rows.end(), row("engine", "8", {}));
        const auto file = folded(rows);
        assert(file.myTags.read() && (idsOf(file.myTags) == Ids{701}));
        for (const auto &ref : file.catalogRows) {
            assert(ref.myTags.read() == (ref.format != "engine") && "each catalog's own set stays with its row");
        }
    }
    assert(folded({row("rekordbox", "1", none), row("onelibrary", "1", none)}).myTags.none());
    assert(folded({row("engine", "8", {})}).myTags.state == MyTags::State::NotCarried);

    // Tagged in one file only, and tagged differently.
    const auto oneOnly = folded({row("rekordbox", "1", none), row("onelibrary", "1", c.of(1))});
    assert(oneOnly.myTags.unread() && (idsOf(oneOnly.myTags) == Ids{701}));
    assert(oneOnly.catalogRows[0].myTags.none() && oneOnly.catalogRows[1].myTags.read());
    assert((idsOf(folded({row("rekordbox", "1", c.of(1)), row("onelibrary", "1", c.of(2))}).myTags) == Ids{701, 702}));

    // One that did not read makes the file unread, whichever comes first.
    const MyTags unread = MyTagCatalog::unreadable("why").of(1);
    assert(folded({row("rekordbox", "1", unread), row("onelibrary", "1", none)}).myTags.unread());
    const auto second = folded({row("rekordbox", "1", c.of(1)), row("onelibrary", "1", unread)});
    assert(second.myTags.unread() && (idsOf(second.myTags) == Ids{701}));
    std::cout << "folding OK\n";
}

}  // namespace

int main()
{
    states();
    order();
    dangling();
    matching();
    folding();
    return 0;
}
