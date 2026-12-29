// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/edited_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::rekordbox
{
class PdbRowWriter;
}

namespace seabass::gui
{

class FormatWriteSession;
class SaveContext;

// Where one catalog lists a track's file: found by its path with letter
// case and Unicode composition folded the way FAT and exFAT fold them
// (application::normalizedPathKey), since another catalog, or the disk,
// may spell a folder in another case (#103), unless the stick says that row
// is another file's (paths::isRowOfFile(), #479). Every row found must be in
// ONE spelling: rows in two spellings are two rows the player may tell
// apart, and which of them is "the track" is not something Seabass can
// know, so that is Ambiguous and the edit is refused.
struct CatalogRows
{
    enum class State
    {
        NoCatalog,  // the stick has no such catalog
        NotListed,  // the catalog does not list the file
        Listed,
        Ambiguous,
        // Its only rows for the file are spelled otherwise, and the stick
        // cannot tell which of two files they mean (#479).
        NotTold,
        // The catalog is there in a form Seabass does not write (an Engine
        // 1.x library, m.db at the library's top level): the edit is
        // refused rather than written to the others alone.
        Unwritable,
    };
    State state = State::NoCatalog;
    // The catalog's own spelling of the path, as stored (Listed).
    std::string spelling;
    // Its rows for the file, in that spelling (Listed).
    std::vector<std::int64_t> ids;
    // It has a row beside those that may mean the file or another of
    // almost the same name: never written (Listed).
    bool besideNotTold = false;
    // The spellings found (Ambiguous).
    std::vector<std::string> spellings;
    // Each listed row's comment, as the catalog holds it (Listed, when
    // read through the stick's index).
    std::vector<std::string> comments;
    // Each listed row's rating in stars, nullopt for none, the same way.
    std::vector<std::optional<int>> ratings;
    // False when a listed row stores a rating Seabass cannot read (text, or
    // above 5 stars), which `ratings` has as none (#425).
    bool ratingsReadable = true;
    // Each listed row's genre, empty for none, the same way (#370).
    std::vector<std::string> genres;
    // False when a listed row names a genre the catalog has no row for:
    // `genres` has it as none, but it is not known to be none.
    bool genresReadable = true;
};

// The file's rows in each catalog of the stick.
struct TrackRows
{
    CatalogRows rekordbox;   // export.pdb
    CatalogRows oneLibrary;  // exportLibrary.db
    CatalogRows engine;      // m.db
    bool listedAnywhere() const;
    // Every catalog there is was read and none has the file. Not the
    // opposite of listedAnywhere(): a catalog may hold it in a way that
    // cannot be told or written.
    bool unlisted() const;
    // The catalogs listing the file hold more than one comment for it,
    // blanks at either end aside: choosing any one of them is then an
    // edit, though it is the one shown (#108).
    bool commentsDisagree() const;
    // The same for the genre, spelled exactly: a genre in other capitals
    // is another spelling to write (#370).
    bool genresDisagree() const;
    // The libraries with a row beside the file's that may be another's
    // (CatalogRows::besideNotTold), for noteRowsNotTold().
    std::set<std::string> besideNotTold() const;
    // Why an edit of this track cannot be staged, one plain sentence; empty
    // when it can.
    std::string refusal() const;
};

// What a change that writes one track into every library of the stick needs
// to find it there, at staging and again at the save.

std::string exportPdbOf(const std::string &pioneerRoot);
std::string engineDbOf(const std::string &enginePath);
// A library that will not say whether it is there is not a missing one: the
// edit would go into the others only and be reported saved (#415). These
// throw then, with a sentence for the summary.
bool isFile(const std::string &path);
bool hasPdb(const std::string &pioneer);
bool hasEngine(const std::string &engine);
bool hasEngine1x(const std::string &pioneer, const std::string &engine);
// True as well for one that will not say: opening it is what fails then.
bool hasOneLibrary(const std::string &pioneer);
// For the files to back up: apply() refuses what will not say, so a file
// that is not clearly gone is named.
bool mayBeThere(const std::string &path);

std::function<std::string(const std::string &)> rekordboxJoin(const std::string &pioneer);
std::function<std::string(const std::string &)> engineJoin(const std::string &engine);

// A catalog's rows for the file `filePath`: `stored` are its (id, path as
// stored) pairs and `onStick` joins a stored path onto the stick the way
// that catalog's reader does. `folders`: the stick's, as listed so far.
template <typename Id>
CatalogRows matchRows(const std::vector<std::pair<Id, std::string>> &stored, const std::string &filePath,
                      const std::function<std::string(const std::string &)> &onStick, infrastructure::paths::FolderNames &folders)
{
    CatalogRows rows;
    rows.state = CatalogRows::State::NotListed;
    const std::string wanted = trackPathKey(filePath);
    std::set<std::string> spellings;
    bool notTold = false;
    for (const auto &[id, path] : stored) {
        const std::string joined = path.empty() ? std::string() : onStick(path);
        if (path.empty() || trackPathKey(joined) != wanted) {
            continue;
        }
        if (const std::optional<bool> same = infrastructure::paths::isRowOfFile(joined, filePath, folders);
            same != std::optional<bool>(true)) {
            notTold = notTold || !same;
            continue;
        }
        spellings.insert(path);
        rows.ids.push_back(static_cast<std::int64_t>(id));
        rows.spelling = path;
    }
    if (spellings.size() > 1) {
        rows.state = CatalogRows::State::Ambiguous;
        rows.spellings.assign(spellings.begin(), spellings.end());
        rows.ids.clear();
        rows.spelling.clear();
    } else if (!spellings.empty()) {
        rows.state = CatalogRows::State::Listed;
        rows.besideNotTold = notTold;
    } else if (notTold) {
        rows.state = CatalogRows::State::NotTold;
    }
    return rows;
}

// The file's rows in each library as this save has it by now: in OneLibrary
// through the save's writer when `writing` or when a change of the save has
// it open, else from a copy read once a save; in Engine in the session's copy
// when a change of the save writes it; in export.pdb through `pdb`.
CatalogRows oneLibraryRowsNow(SaveContext &ctx, const std::string &pioneer, const std::string &filePath, bool writing);
CatalogRows engineRowsNow(SaveContext &ctx, const std::string &engine, const std::string &filePath,
                          const FormatWriteSession *writing);
CatalogRows pdbRows(const infrastructure::rekordbox::PdbRowWriter &pdb, const std::string &pioneer,
                    const std::string &filePath, infrastructure::paths::FolderNames &folders);

// The rows of one library ("rekordbox", "onelibrary", "engine") that name a
// file, by id, as this save has it by now, each file spelled as the library's
// reader spells it. `catalog` is the library's folder. Throws where it cannot be
// read, and at a path that can't be converted. EveryRow: a row that names no
// file too, with an empty one, and one whose path can't be converted is left
// out and logged, the others stand.
enum class NumbersOf { RowsWithAFile, EveryRow };
std::vector<std::pair<std::int64_t, std::string>> filesNamedNow(SaveContext &ctx, const std::string &format,
                                                                const std::string &catalog,
                                                                NumbersOf numbersOf = NumbersOf::RowsWithAFile);

}  // namespace seabass::gui
