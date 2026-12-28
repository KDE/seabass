// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace seabass::domain
{

// One of rekordbox's My Tags, as a catalog of the stick holds it (#369).
struct MyTag
{
    // The catalog's own ids. In rekordbox 7.2.18's exports exportExt.pdb and
    // exportLibrary.db carry the same ones, and a rename or a move keeps
    // them; an older export was seen whose two files differ. So ids are
    // compared by sameMyTag(), never on their own. A category's id is its
    // number, 1 and up.
    std::uint32_t id = 0;
    std::uint32_t categoryId = 0;
    std::string category;
    std::string name;

    bool operator==(const MyTag &) const = default;
};

// Every tag one catalog knows, tagged or not.
struct MyTagVocabulary
{
    struct Category
    {
        std::uint32_t id = 0;
        std::string name;

        bool operator==(const Category &) const = default;
    };
    std::vector<Category> categories;  // in rekordbox's order
    std::vector<MyTag> tags;           // category by category, each in rekordbox's order
    // False when a row of it did not read: a tag missing here may still be on
    // the stick, and must not be taken for deleted.
    bool complete = true;

    const MyTag *find(std::uint32_t id) const;
};

// The My Tags of one track in one catalog, or folded over a file's catalogs.
struct MyTags
{
    enum class State {
        // The catalog has no My Tags at all: an Engine library, a stick
        // without exportExt.pdb, a backup of the metadata. Says nothing about
        // the track's tags.
        NotCarried,
        // It has them, and this track's could not all be read, or two
        // catalogs of the stick disagree about them (foldMyTags()). `tags` is
        // what did read. Never "no tags": nothing may be ticked, written or
        // removed on the strength of it.
        Unread,
        // `tags` is the whole set. Empty: the track has none.
        Read,
    };
    State state = State::NotCarried;
    std::vector<MyTag> tags;  // in the vocabulary's order
    // Of the catalog the tags were read from, shared by all its tracks. Null
    // where there is none, or where the whole file did not read.
    std::shared_ptr<const MyTagVocabulary> vocabulary;

    bool read() const { return state == State::Read; }
    bool unread() const { return state == State::Unread; }
    // Read, and none: the one state that says the DJ gave the track no tag.
    bool none() const { return read() && tags.empty(); }
};

// Whether tag `a` of `in` and tag `b` of `other` are one tag: by id where
// both vocabularies hold the id, else by category and name.
bool sameMyTag(const MyTags &in, const MyTag &a, const MyTags &other, const MyTag &b);

// Whether both were read and hold the same tags, in any order.
bool sameMyTags(const MyTags &a, const MyTags &b);

// Folds another catalog row's tags of the same file into `into`. A row that
// carries none changes nothing. One unread makes the file unread, and so do
// two that differ: `tags` is then every tag either row has.
void foldMyTags(MyTags &into, const MyTags &from);

// What a reader found in one catalog's tag tables, put together into each
// track's tags. The two catalogs differ only in how the rows are stored, so
// what a damaged or dangling row means is decided here, once.
class MyTagCatalog
{
public:
    // A row of the tag table: a category or a tag.
    struct Row
    {
        std::uint32_t id = 0;
        bool isCategory = false;
        std::uint32_t categoryId = 0;  // of a tag
        std::uint32_t position = 0;    // among the categories, or in its category
        std::string name;
    };
    // A row of the table that says which track has which tag.
    struct Link
    {
        std::uint32_t trackId = 0;
        std::uint32_t tagId = 0;
    };

    // The catalog carries no My Tags.
    MyTagCatalog() = default;
    // It does, and they cannot be read, for this reason: every track's are
    // unread.
    static MyTagCatalog unreadable(std::string why);
    // `rowsLost`: how many rows of the tag table did not read. A link to a
    // tag no row gives leaves that track's tags unread. A link to a track the
    // catalog does not list (`isTrack`) is passed over.
    MyTagCatalog(const std::vector<Row> &rows, std::size_t rowsLost, const std::vector<Link> &links,
                 const std::function<bool(std::uint32_t)> &isTrack);

    MyTags of(std::uint32_t trackId) const;
    // Null as MyTags::vocabulary.
    const std::shared_ptr<const MyTagVocabulary> &vocabulary() const { return m_vocabulary; }
    // What did not read or was passed over, and why, in words for a log.
    const std::vector<std::string> &notes() const { return m_notes; }

private:
    MyTags::State m_state = MyTags::State::NotCarried;  // of a track nothing is known against
    std::shared_ptr<const MyTagVocabulary> m_vocabulary;
    std::map<std::uint32_t, std::vector<MyTag>> m_tagsByTrack;
    std::set<std::uint32_t> m_unreadTracks;
    std::vector<std::string> m_notes;
};

}  // namespace seabass::domain
