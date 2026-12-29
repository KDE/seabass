// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <set>
#include <functional>
#include <QString>
#include <QtGlobal>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/playlist_path.hpp"
#include "domain/playlist_sync.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "domain/playlist_tracks_deletion.hpp"
#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::infrastructure::rekordbox
{
class PdbRowWriter;
}
namespace seabass::infrastructure::onelibrary
{
class OneLibraryCueWriter;
}

namespace seabass::gui
{

// Between the playlist and the file in the ids of a track's add, remove
// and move ("addcue:add-to-playlist:<playlist>" \x1f "<file>"): \x1f, not
// "|", which a playlist name can hold (#329).
inline constexpr QChar PlaylistFileSeparator{u'\x1f'};

// A playlist's tracks across every library on the stick, with what
// deleting them would come to, when the asker wanted them (Browse's
// "Delete playlist and its tracks"). playlistWhereabouts() never reads
// them: PlaylistEditController does, beside it, in the same turn off the
// GUI thread.
struct PlaylistTracksRead
{
    domain::PlaylistTracksDeletion plan;
    // Libraries the stick has whose tracks could not be read, or why none
    // could: with either, which files another playlist still uses is not
    // known, and nothing may be deleted.
    QStringList unreadable;
    QString error;
    // Why the songs in Engine's playlists did not read, or empty (#647): the
    // plan does not know what they hold. The save asks again, and throws.
    std::string enginePlaylistsUnread;
};

// Where a playlist at `playlist` (its full path, "Folder/List") is on the
// stick, read now, each library opened once: libraries are "rekordbox",
// "onelibrary", "engine". Slow on a stick (each catalog is read whole), so
// Browse asks it off the GUI thread.
struct FolderContents;
struct TrackDeletePlan;  // gui/edit/track_delete_plan.hpp
struct RenameReach;
struct PlaylistWhereabouts
{
    // The libraries the stick has at all: where a new playlist goes.
    QStringList onStick;
    // The ones holding a playlist at that path: what an edit of it writes,
    // and backs up.
    QStringList having;
    // The ones where more than one playlist spells that path (two of one
    // name in a folder, or a name holding a "/"): editing by path would
    // have to guess there, so Browse refuses, and the changes fail rather
    // than guess if it happens by Save.
    QStringList several;
    // The ones taken out of `several` by an asker that knew the titles:
    // another playlist has the path there too. Empty from
    // playlistWhereabouts() itself.
    QStringList toldApart;
    // The ones where the node at that path is a folder (rekordbox,
    // OneLibrary), counted in `having` all the same. A folder is not the
    // playlist Browse lists by that name: it takes no tracks, and an add,
    // a rename or a delete of the playlist leaves that library alone.
    QStringList folders;
    // The ones where other playlists lie below the node at that path, also
    // counted in `having`. Engine has no folders of its own kind: a
    // playlist holding others is one, and keeps tracks of its own. A
    // delete of it would take the ones inside along, so Browse's delete
    // leaves that library alone; a rekordbox or OneLibrary folder holding
    // playlists is listed here too.
    QStringList holdingOthers;
    // The ones where the node at that path holds tracks of its own (only
    // Engine DJ is asked: a rekordbox or OneLibrary playlist takes tracks
    // whatever it holds now). An Engine row holding tracks is a playlist,
    // and one holding tracks and playlists is left as it is.
    QStringList holdingTracks;
    // The titles, top level first, of the node at that path, by library;
    // none for a library in `several`. Two libraries may spell one path
    // with other titles: "A/B" at the top level, and B in the folder A.
    std::map<QString, std::vector<std::string>> titles;
    // Asked with a file: the libraries on the stick with a row for it,
    // looked up as AddToPlaylistChange looks it up (export.pdb by its path
    // on the stick, OneLibrary's content rows, Engine's tracks by the path
    // relative to the library). A library holding the playlist that is not
    // here would be left alone by an add, so Browse asks first.
    QStringList withFile;
    // Those whose only rows for it may be those of another file of almost
    // the same name (#479): not "no row", so an add is refused with the
    // reason (rowNotToldWhy()), never asked about as one of the others.
    QStringList fileNotTold;
    // Asked with several files (playlistWhereaboutsOfFiles): the same two
    // answers for each, by the file as it was asked.
    struct FileRows
    {
        QStringList withFile;
        QStringList fileNotTold;
    };
    std::map<std::string, FileRows> files;
    // Set by the asker that read them (see PlaylistTracksRead); null from
    // playlistWhereabouts() itself.
    std::shared_ptr<const PlaylistTracksRead> tracks;
    // The ones on the stick whose file is there but could not be read
    // (or not even looked at): counted in `onStick` and nowhere else. Not
    // having the playlist is not known of them, so every caller refuses
    // the edit while any is here, saying so, rather than leave such a
    // library out or make the playlist there a second time.
    QStringList unreadable;
    // Set by the asker that read it (a rename, a move): the smart playlists
    // Engine files under its playlist there (smartlistsRefusal).
    int smartlists = 0;
    // Set by the asker that read it (a rename): what it takes along
    // (renameReach); null from playlistWhereabouts() itself.
    std::shared_ptr<const RenameReach> reach;
    // Set by the asker that read them (a folder's delete): what the
    // folder holds (folderContents), `onStick` and `unreadable` copied
    // from it; null from playlistWhereabouts() itself.
    std::shared_ptr<const FolderContents> folder;
    // Set by the asker that read them (the delete of tracks), one for each
    // file asked about; nothing else here is then.
    std::shared_ptr<const std::vector<TrackDeletePlan>> trackDeletes;
    // Asked by titles (playlistWhereaboutsByTitles): the libraries where
    // two playlists at the level of those titles (the node's siblings, it
    // among them, whether it is there yet or not) share a title, with the
    // first such title. An order of that level is keyed on titles
    // (ReorderPlaylistsChange), so it cannot be written there, and Browse
    // refuses it when the drop is staged. Empty from playlistWhereabouts().
    std::map<QString, std::string> levelTwice;
    // The playlists and folders whose name only looks like the one asked
    // for (#512, application::comparePlaylistNames): spelled otherwise, yet
    // the same name (an accent stored another way: sameName) or the same
    // but for capitals (capitalsOnly). Never in `having`: an edit of the
    // playlist asked for does not reach them. Asked for a new name, the
    // first is a clash as `having` is, the second a note. A library with
    // only that exact spelling is in neither.
    struct LookAlike
    {
        QString library;
        // As that library spells it: its path, and its titles from the top
        // level down.
        std::string path;
        std::vector<std::string> titles;
        bool capitalsOnly = false;
        // A folder there, as its library counts one; Engine's
        // playlists by path are never marked.
        bool folder = false;
    };
    std::vector<LookAlike> lookAlikes;
};
PlaylistWhereabouts playlistWhereabouts(const QString &pioneerRoot, const QString &enginePath, const std::string &playlist,
                                        const std::string &filePath = {});
// The same for many files, each library's rows read once for all of them
// (PlaylistWhereabouts::files; `withFile` and `fileNotTold` stay empty).
PlaylistWhereabouts playlistWhereaboutsOfFiles(const QString &pioneerRoot, const QString &enginePath,
                                               const std::string &playlist, const std::vector<std::string> &files);

// The words every place says about a look-alike of the name asked for
// (#512, PlaylistWhereabouts::lookAlikes), so New Playlist, Rename, the
// track import and Playlist Export say it alike. `whatToDo` ends it.
// sameNameWords: the stick has the name already, its accents stored
// another way. capitalsOnlyWords: one differing only in capitals.
// `except`: a node spelled so is not counted (the playlist being renamed
// itself). `opening` names whose it is ("There is already", "The other
// stick already has"). Empty when there is no such look-alike.
std::string sameNameWords(const PlaylistWhereabouts &where, const std::string &whatToDo, const std::string &except = {},
                          const std::string &opening = "There is already");
std::string capitalsOnlyWords(const PlaylistWhereabouts &where, const std::string &whatToDo,
                              const std::string &except = {}, const std::string &opening = "There is already");

// What an edit of the one playlist `wanted` reaches of the libraries
// having something at its path: the one place that decides it (#324).
struct PlaylistReach
{
    // Where it is that playlist: what the edit writes.
    QStringList libraries;
    // Where the node there is a folder, or holds other playlists, which a
    // delete would take along (PlaylistWhereabouts::folders,
    // holdingOthers).
    QStringList folders;
    QStringList holding;
    // Where it is another playlist, of other titles, that only reads the
    // same.
    QStringList others;
    // Asked without titles, and the libraries hold playlists of different
    // ones: which is meant is not known. They are here, none in `libraries`.
    QStringList undecided;
    // The playlist's titles: those asked for, else the ones every library
    // in `libraries` agrees on.
    std::optional<domain::PlaylistPath> path;

    QStringList leftAlone() const { return folders + holding + others; }
};
PlaylistReach playlistReach(const PlaylistWhereabouts &where, const std::optional<domain::PlaylistPath> &wanted);
// The same for an edit of the playlist's tracks, which a folder or a
// playlist holding others does not stop here: `folders` and `holding` stay
// empty, and the edit has rules of its own for those.
PlaylistReach trackEditReach(PlaylistWhereabouts where, const std::optional<domain::PlaylistPath> &wanted);

// Which one playlist an edit of its tracks is for, where a path can read
// the same for two (#324): its titles, checked again at Save.
struct OnlyPlaylist
{
    // None: by the path alone.
    std::optional<domain::PlaylistPath> path;
    // The libraries the stager left out because the path is another
    // playlist there: the save's summary says so once the save lands.
    QStringList others;
};

// The same, for the playlist these titles name from the top level down
// (#347): a title may hold a "/", so "AC/DC" and a folder "AC" holding
// "DC" are two nodes here, never one path. `several`: two nodes of these
// titles (one name twice in a folder). `folders`: the node is a folder as
// its library counts one (Engine: a playlist holding others, also in
// `holdingOthers`). `spellingShared`: another node of other titles reads
// as the same joined path there, so a track's membership, which names its
// playlist by that path, cannot tell the two apart. `withFile` stays empty.
struct PlaylistTitlesWhereabouts : PlaylistWhereabouts
{
    QStringList spellingShared;
};
PlaylistTitlesWhereabouts playlistWhereaboutsByTitles(const QString &pioneerRoot, const QString &enginePath,
                                                      const std::vector<std::string> &titles);

// The nodes of a library's playlist tree (export.pdb's or OneLibrary's
// playlistTree()) that `titles` name, each level found among the children
// of the one above by its own title, never by cutting a spelling: none,
// one, or two of one name in one folder.
template<typename Node>
std::vector<Node> playlistNodesByTitles(const std::vector<Node> &tree, const std::vector<std::string> &titles)
{
    std::vector<Node> level;
    std::vector<decltype(Node::id)> parents{0};
    for (std::size_t i = 0; i < titles.size(); ++i) {
        level.clear();
        for (const Node &node : tree) {
            if (node.name == titles[i] && std::find(parents.begin(), parents.end(), node.parentId) != parents.end()) {
                level.push_back(node);
            }
        }
        parents.clear();
        for (const Node &node : level) {
            parents.push_back(node.id);
        }
    }
    return level;
}

// Every playlist one library holds, by full path ("Folder/List"), folders
// left out, read now: catalog is "rekordbox" or "onelibrary" with the
// PIONEER folder, or "engine" with the Engine Library folder. What the
// tracks' memberships cannot say: an empty playlist holds none. `error`
// says why the library could not be read, empty when it could be, whether
// or not it holds any playlist: "no playlists" and "could not read" are
// not the same, and the callers show the difference where the playlists
// would be (#159).
struct PlaylistPathsRead
{
    std::vector<std::string> paths;
    // Every node, folders included (Engine counts any playlist with
    // children as a folder, and the Rename dialog wants its title too),
    // as its spelled path and its titles from the top level down. A title
    // may hold a "/", so the path cannot be cut back into them (#327,
    // #328). A stopgap for #324's playlist path type.
    struct Node
    {
        std::string path;
        std::vector<std::string> titles;
        // A folder as its library counts one: in export.pdb and OneLibrary
        // it holds no tracks, in Engine it is a playlist with children,
        // which may.
        bool folder = false;
        // The library's own id of the node: what PlaylistMembership's
        // playlistId carries for its tracks.
        std::int64_t id = 0;
    };
    std::vector<Node> nodes;
    std::string error;
};
PlaylistPathsRead playlistPathsIn(const std::string &catalog, const std::string &path);

// Every library's playlist tree on the stick, each read once: for asking
// many playlists' whereabouts (playlistWhereaboutsByTitlesIn) of one
// read, as the track import does for the playlists of a folder (#461).
// A library not on the stick is not in `libraries`; one that could not be
// read is, `unreadable`.
struct PlaylistTreesRead
{
    struct Library
    {
        QString name;  // "rekordbox", "onelibrary", "engine"
        bool unreadable = false;
        PlaylistPathsRead read;
    };
    std::vector<Library> libraries;
};
PlaylistTreesRead readPlaylistTrees(const QString &pioneerRoot, const QString &enginePath);
// playlistWhereaboutsByTitles(), of trees read before.
PlaylistTitlesWhereabouts playlistWhereaboutsByTitlesIn(const PlaylistTreesRead &trees,
                                                        const std::vector<std::string> &titles);

// Every library's playlists and the pairings (#361), read from the stick,
// and what Browse allows on them because of a pairing. Browse asks it when a
// rename is staged and Library Health before its text names one (#420), so
// that the text never names a rename Browse refuses.
struct PairedPlaylists
{
    std::vector<PlaylistPathsRead::Node> engine;
    std::vector<PlaylistPathsRead::Node> rekordbox;
    std::vector<PlaylistPathsRead::Node> oneLibrary;
    domain::PlaylistTracksChildren pairs;
    QStringList unreadable;

    static PairedPlaylists read(const QString &pioneerRoot, const QString &enginePath);
    // Whether `from` and `to` are one playlist that has two names now: a
    // folder and the Engine playlist it is paired with, or the tracks
    // playlist in that folder in the one Pioneer library and in the other;
    // or one name whose accents are stored in two ways (#443). Never where a
    // library has both.
    bool joins(const std::string &from, const std::string &to) const;
    // Whether Browse renames `from` to `to`: nothing has that name, or it
    // joins two.
    bool allowsRename(const std::string &from, const std::string &to) const;
};
// #443. The playlists that wait because the tracks playlist Seabass made
// (#361) was moved from its folder into one inside that, its name kept: the
// folder's, which would get a second one, and the moved one, which Engine
// would get beside its own. By path, with why and what to do. Not where it
// left the folder altogether: that says it is the person's own.
std::map<std::string, QString> tracksChildrenFurtherDown(const PairedPlaylists &stick);

// #443. A new name as Browse takes it for the playlist or folder these
// titles name: its accents composed, as typing gives them, so that a name
// confirmed as it is ends stored that way. In a folder whose own name is
// stored otherwise, "<folder> tracks" is what Seabass calls the playlist it
// makes there (#361), to the byte.
std::string typedPlaylistName(const std::vector<std::string> &titles, const std::string &name);
// Whether `path` has any letter an accent could be in.
bool holdsAccents(const std::string &path);
// #443: playlists or folders whose names look the same and are not, an
// accent being stored in two ways: a conflict, in place of the findings for
// the paths of `differing` it `covers`. Compared, each would be missing
// where the other is. `path` is the name as it is typed.
struct AccentConflict
{
    std::string path;
    std::set<std::string> covers;
    QString text;
};
std::vector<AccentConflict> accentConflicts(const std::vector<std::string> &differing, const PairedPlaylists &stick);

// #421: what Library Health says of a playlist inside `moved` (its row's
// name), which is not in the same place in every library.
QString insideMovedPlaylistText(const std::string &moved);
// Whether the stick under `pioneerRoot` can hold `path` back as
// heldBackFromFollowing() asks it
// at all: its name holds accents, or Seabass paired a tracks playlist
// there (or that is not known). Without it the stick is not read.
bool mayBeHeldBackFromFollowing(const QString &pioneerRoot, const std::string &path);

// Whether the Pioneer library `format` with these `nodes` has the playlist
// `path`: a playlist, or a folder paired with a tracks playlist that is in
// it. Another folder of that name is none: following the playlist there
// makes one in it.
bool pioneerHasPlaylist(const std::vector<PlaylistPathsRead::Node> &nodes, const domain::PlaylistTracksChildren &pairs,
                        const std::string &format, const std::string &path);

// What a rename of Engine's playlist at path `from` to `to` takes along
// (#324). Engine only: in export.pdb and OneLibrary a playlist holds no
// others, and a folder is not renamed. `titles`: of the one playlist of
// these titles, where another reads as `from` too; without them, of all
// that do.
struct RenameReach {
    // The paths, as the stick has them, of the playlists the tree holds
    // in it: by their titles, never because a path starts with `from`.
    QStringList inside;
    // The paths those would read as under `to` that another playlist or
    // folder of any library on the stick is spelled as already.
    QStringList taken;
    // The libraries that could not be read.
    QStringList unreadable;
    // #420: PairedPlaylists::joins(), so `to` being there is no reason to
    // refuse the rename.
    bool joinsPaired = false;
};
// Why Engine's playlist with `count` smart playlists filed under it is not
// renamed or moved, and what to do: Browse says it before it stages one, and
// Save again.
std::string smartlistsRefusal(int count);
// `folder`: a folder rename (RenameFolderChange), which renames the
// folder in rekordbox and OneLibrary too: what it holds there is inside
// as well. Otherwise only Engine's playlist holds others.
RenameReach renameReach(const QString &pioneerRoot, const QString &enginePath, const std::string &from, const std::string &to,
                        const std::vector<std::string> &titles = {}, bool folder = false);

// #361: a "<name> tracks" playlist Seabass made on the Pioneer side holds
// the own tracks of the Engine playlist "<name>". Moves the memberships of
// such a paired child in `tracks` (catalog `format`, "rekordbox" or
// "onelibrary", read from the stick at `pioneerPath`) to its folder, so
// whatever compares playlists sees Engine's playlist, never one of its
// own. Nothing for "engine" or a stick with no pairing. Throws, saying
// what, why and what next, when the pairing file or the library's
// playlists cannot be read: compared without the fold, the child would
// pass for a playlist of its own. Returns how many memberships moved.
// `engineTracks`, the Engine catalog of the same stick (nullptr when there
// is none): a child renamed on the Pioneer side folds only while it holds
// nothing but tracks of its Engine playlist (#392).
// `unsure`, if given with the Engine library's path, gets the renamed
// children Seabass cannot tell are still its own (#411).
int foldPairedTracksChildren(std::vector<domain::Track> &tracks, const std::string &format,
                             const std::string &pioneerPath, const std::vector<domain::Track> *engineTracks,
                             const std::string &enginePath = {}, std::vector<domain::UnsureTracksChild> *unsure = nullptr);

// #411: one Engine playlist whose tracks may or may not be in a renamed
// playlist on the Pioneer side: a conflict, in place of the findings for
// the paths it `covers`. `text` says why and what the user can do.
struct TracksChildConflict
{
    std::string enginePath;
    std::set<std::string> covers;
    QString text;
    // Playlists that keep their own row, but cannot be followed before
    // this is settled: another one of Engine's where the folder is now, and
    // where a follow would make a second copy (#420): Engine's playlist that
    // may be the paired one and those inside it, where rekordbox or
    // OneLibrary lacks one, and those inside the folder that Engine lacks.
    std::set<std::string> holds;
};
// `stick`: what the text and the playlists held go by.
std::vector<TracksChildConflict> tracksChildConflicts(const std::vector<domain::UnsureTracksChild> &unsure,
                                                      const PairedPlaylists &stick);

// #421. One playlist the libraries have in different folders: a folder of
// the Pioneer side and the Engine playlist it is paired with, moved in one
// library only.
struct MovedPlaylist
{
    // Its titles from the top level down in every library on the stick, by
    // the library ("rekordbox", "onelibrary", "engine"); the last is the
    // same in all.
    std::map<std::string, std::vector<std::string>> places;
    // The libraries that have the folder each place is in, by the place's
    // titles: a save makes it in the others, and not where it went since.
    std::map<std::vector<std::string>, std::set<std::string>> folderThere;
    // The spelled paths of the places, and of what is inside them: those
    // follow the folder, so they are not compared on their own before.
    std::set<std::string> paths;
    std::set<std::string> inside;
    // Its tracks are not the same in every library either.
    bool tracksDiffer = false;
    // Its id in each library, so that a save takes no other playlist put in
    // its place since for it.
    std::map<std::string, std::int64_t> ids;
    // The pairings that say so, as the check read them.
    std::vector<domain::PlaylistTracksChild> pairs;
};
// #502. A folder of the Pioneer side and the Engine playlist it is paired
// with, not in one place and not a MovedPlaylist: too few of the tracks are
// the same, the name is another, or something is in the way. A question of
// its own: followed, a playlist inside the one would make that one a second
// time where the library lacks it. Only while Engine has nothing at the
// folder's place: with another playlist there, there is no second to make.
struct PlaylistApart
{
    std::string name;             // the folder's path, in the first library that has it apart
    std::string engineList;       // the Engine playlist's
    std::set<std::string> paths;  // the rows it stands for
    std::set<std::string> inside; // held back until it is settled
    QString text;                 // why, and what to do
};
// Why the playlist `path` waits for `question`, or empty: it is inside one of
// the two, or is one of them.
QString heldByPlaylistApart(const PlaylistApart &question, const std::string &path);

// Those of `catalogs` (every library on the stick, their paired children
// folded: foldPairedTracksChildren()). Only where one move settles it, so
// that all libraries agree after it: each Pioneer library has the folder
// paired with that one Engine playlist, which is still the paired one (by
// its id, and its path or its name with half of the tracks); each has one
// node there; and no library has anything else at another's place. The rest
// is compared by its paths, as ever. Not those `unsure` names: they are a
// conflict (#411).
// `unread`, when given, is set where it cannot tell: the pairings, a
// playlist tree or a library on the stick that did not read. `apart`, when
// given, gets those that are apart and not among the returned (#502); one
// returned that is inside such a one waits with it, and is left out.
std::vector<MovedPlaylist> movedPlaylists(const std::vector<domain::PlaylistCatalog> &catalogs, const std::string &pioneerPath,
                                          const std::string &enginePath, const std::vector<domain::UnsureTracksChild> &unsure,
                                          bool *unread = nullptr, std::vector<PlaylistApart> *apart = nullptr);

// #443: movedPlaylists() of the stick as it is now, from every library's
// tracks as the check reads them (LibraryCatalogCache), folded as it folds
// them. `unknown`: it cannot tell, a library, a playlist tree or the
// pairings did not read. Throws application::OperationCancelled.
struct MovedPlaylistsNow
{
    std::vector<MovedPlaylist> moved;
    std::vector<PlaylistApart> apart;
    bool unknown = false;
};
MovedPlaylistsNow movedPlaylistsNow(const QString &pioneerRoot, const QString &enginePath, application::CancellationToken cancel);
// #443: why Library Health's check of `stick` gives the playlist `path`
// no row to follow, or empty: the tracks playlist Seabass made moved
// further down (tracksChildrenFurtherDown), a paired folder above it that
// is not in the same place in every library (`movedNow`, asked only where
// a pairing says a folder and its Engine playlist are apart; when it
// cannot tell, that holds it back too), or a name stored in two ways
// (accentConflicts). A follow staged before the stick changed asks it
// again at Save. Not asked: tracksChildConflicts' playlists held.
QString heldBackFromFollowing(const PairedPlaylists &stick, const std::string &path,
                              const std::function<const MovedPlaylistsNow &()> &movedNow);

// What a folder these titles name holds, in every library on the stick,
// read now: what a delete of it would take along. Slow on a stick (each
// catalog is read whole), so Browse asks it off the GUI thread.
struct FolderContents
{
    // The libraries the stick has at all, and those whose file is there
    // but could not be read (counted in `onStick` too), as in
    // PlaylistWhereabouts.
    QStringList onStick;
    QStringList unreadable;
    // The libraries holding a node of these titles.
    QStringList having;
    // A node at or below the folder that another node of that library
    // spells the same (two of one name in one folder, or a title holding
    // a "/"): its spelled path and the libraries. Edits that name a
    // playlist by its path would have to guess there.
    std::string severalPath;
    QStringList several;
    // A node at or below the folder, the folder itself first, then every
    // node inside it, a parent before its children.
    struct Node
    {
        std::string path;
        std::vector<std::string> titles;
        // The libraries where it is a folder (rekordbox, OneLibrary: a
        // folder node; Engine: a row holding others) and those where it
        // is a playlist (Engine: a row holding none, which may be an
        // empty folder made by Seabass; `engineLeaf` says so).
        QStringList folderIn;
        QStringList playlistIn;
        bool engineLeaf = false;
        // Engine's row lists tracks of its own. Read only for a row that
        // could be taken for a folder (one holding others, or one no other
        // library calls a playlist).
        bool engineTracks = false;
    };
    std::vector<Node> nodes;
};
FolderContents folderContents(const QString &pioneerRoot, const QString &enginePath,
                              const std::vector<std::string> &titles);

// What a folder holds, as one sorted entry per node (the folder itself
// among them): its spelled path, then the libraries where it is a folder,
// then those where it is a playlist, apart by FolderEntrySeparator; a
// node some library calls a folder whose Engine row lists tracks of its
// own ends with one more part, FolderEntryEngineTracks. Two readings of
// one folder that give the same entries hold the same playlists and
// subfolders, in the same libraries.
inline constexpr QChar FolderEntrySeparator = u'\x1f';
inline constexpr QLatin1StringView FolderEntryEngineTracks = QLatin1StringView("engine-tracks");
QStringList folderEntries(const FolderContents &contents);
// How `now` differs from `expected` (both folderEntries()), in words for
// an error: a few of the nodes that are new, gone or changed. Empty when
// they are the same, and never empty when they are not.
QString folderDrift(const QStringList &expected, const QStringList &now);
// The entries with each Engine row counted as a folder: Engine has no
// folder type, so a folder row whose playlists were deleted reads as a
// playlist.
QStringList engineRowsAsFolders(QStringList entries);
// Whether `now` is `expected` without the nodes that are playlists only
// (the folder's playlists deleted, its folders left), and something of
// them is gone: what a save that deleted the playlists and stopped before
// the folder leaves.
bool onlyItsPlaylistsAreGone(const QStringList &expected, const QStringList &now);

// What the user saw in a folder when choosing to delete it, shared by
// every change that delete staged. Each looks at the stick again before
// the save writes anything (beforeSave) and is refused when the folder
// is not as it was then: the delete was chosen for what it held, so a
// playlist that came in since is never taken along unasked.
struct FolderDeleteGuard
{
    QString pioneerRoot;
    QString enginePath;
    std::vector<std::string> titles;
    // folderEntries() of the folder when the user chose to delete it.
    QStringList expected;
    // The spelled paths of the folder and its subfolders: what is left
    // of it once its playlists are deleted, in the save's second half.
    QStringList folderPaths;
    // The ids of the playlist deletes staged with it, empty for a folder
    // holding no playlists.
    QStringList playlistIds;
};

class SaveContext;

// Why createPlaylistIn refuses to create `playlist` with these titles,
// empty when it does not: a path holding a "/" without titles that spell
// it may be a playlist inside a folder or one top-level playlist whose
// name holds the "/", and Seabass cannot tell (#324). A page staging a
// create asks it first, so the refusal comes before Save, not after its
// backups. The text ends with the next step: scan again, stage again.
std::string createRefusalFor(const std::string &playlist, const std::vector<std::string> &titles);

// Creates an empty playlist at `playlist` ("Folder/List") in each library
// named ("rekordbox", "onelibrary", "engine") that has none at that path
// by now, during a save, each through its own writer (#62's reference
// export for the two rekordbox ones), last in its level. A path with a
// folder goes into that folder, which export.pdb and OneLibrary must
// already have. Engine builds the folders it lacks only from `titles`:
// the playlist's titles from the top level down, as the library it is
// followed from has them, used when they spell `playlist` (a title may
// hold a "/", #327; a stopgap for #324). Without them Engine, too, needs
// the folder. Returns the libraries it was created in;
// throws when one cannot be written or holds the path more than once.
// makeFolders, with titles that spell `playlist`: every library finds
// the playlist and each folder above it by its titles, never by the
// spelled path, and makes the folders it lacks, so a playlist exported
// into a folder the stick lacks gets it in every library, and a title
// with a "/" ("AC/DC") arrives as that one title, beside a folder "AC"
// holding "DC" if the stick has one (#347).
// CreatePlaylistChange and AlignPlaylistChange (a playlist only some
// libraries have, followed from one that has it) both create through it.
// export.pdb's rows go into the save's shared buffer (sharedPdbRows()): a
// caller that opens the file itself afterwards lands them first
// (SaveContext::landHeldWrites()).
// onlyLook: makes nothing, and returns the libraries it would be made in;
// throws where one of them cannot take it.
QStringList createPlaylistIn(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                             const std::string &playlist, const QStringList &libraries, int itemCountHint,
                             const char *label, const std::vector<std::string> &titles = {},
                             bool makeFolders = false, bool onlyLook = false);

// Creates the playlist at `titles` in the Engine library whose write
// session root is `writeRoot` (createEnginePlaylist), then marks in
// Seabass's own side store on the stick (<stick>/Seabass/engine-folders,
// one file per Engine library, keyed by the playlist entity UUID) every
// row the call made as a folder: each level of `titles` that did not exist
// before the call, and the last level as well when `folderLast` (it is
// the folder itself, as CreateFolderChange's is). The store file is
// backed up through `ctx` before it is written, so Undo Last Save takes
// the marks back with the rows. Engine's database is never marked
// (#360). Returns the new playlist's id.
std::int64_t createEnginePlaylistMarkingFolders(SaveContext &ctx, const std::string &enginePath,
                                                 const std::string &writeRoot, const std::vector<std::string> &titles,
                                                 bool spellingMayRepeat, bool folderLast, const std::string &label);

// After a save renamed or moved Engine playlist rows at `writeRoot` (a
// write session's root): re-reads the folder-marks side store on the stick
// strictly and rewrites it with the marks that still match their rows,
// each carrying its row's title and parentListId as the save left them,
// so a marked folder the save renamed or moved still reads as a folder
// after a restart, and a mark whose row is gone or holds tracks now is
// dropped. Runs inside the save, under the stick lock. Throws when the
// stick root or library uuid is gone, the store cannot be read, or the
// write fails, so the save fails and says so instead of losing a mark
// quietly (#360).
void refreshEngineFolderMarksAfterTreeEdit(SaveContext &ctx, const std::string &enginePath,
                                           const std::string &writeRoot, const std::string &label,
                                           const std::string &whatFor,
                                           const std::set<std::int64_t> &changedIds = {});

// The folder-marks side store file of the Engine library at `enginePath`
// as a backup target (removeOnRestoreIfAbsent, so Undo Last Save removes
// a file the save created), or nothing when the library is not on a
// stick or its uuid cannot be read. For every change whose filesToBackup
// lists what it writes in Engine: the store is one of those writes (#360).
std::vector<BackupTarget> engineFolderMarksBackupTargets(const QString &enginePath, const char *label);

// Creates an empty playlist at the top level, last there, in every
// library on the stick named, each through its own writer (#62's
// reference export for the two rekordbox ones). A library that has a
// playlist of that name by Save is left alone (made since, by the player
// or rekordbox); nothing created anywhere is a skip.
class CreatePlaylistChange : public PendingChange
{
public:
    // itemCountHint: how many changes the save this is staged in writes
    // to each library, when it is the first of them: the first change to
    // write a library decides whether the save works on a scratch copy of
    // it, and a lone playlist's 1 would decide "no" for a batch of two
    // hundred imports staged behind it.
    CreatePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries,
                         int itemCountHint = 1);

    // Makes this playlist one unit with the changes that carry `key`: a
    // playlist made for the tracks imported into it is not left behind
    // empty by a cancel before the first of them.
    void tieTo(const QString &key) { m_unitKey = key; }
    QStringList unitKeys() const override;
    // Staged by the track import: an id of its own ("addcue:import:"), so
    // that the playlist editor's change for the same playlist, staged
    // after it, is staged beside it and not over it (which would undo the
    // tie above, and take the editor's change away with the import's).
    // Both may stand in one save: a playlist that is there by its turn is
    // not made again.
    // And such a playlist is made in each library with the first track that
    // goes into it there, never before (#528): a save that ends without one,
    // cancelled or with every track left out, leaves no empty playlist.
    void stageForImport() { m_forImport = true; }
    // Beside tracks imported in the same save, which its summary counts.
    void notAUnit() { m_countsAsUnit = false; }
    // Made inside its folders, each one a library lacks made first: the
    // playlist's titles from the top level down, spelling its path; a
    // title may hold a "/" (createPlaylistIn's makeFolders).
    void makeFoldersFrom(std::vector<std::string> titles) { m_folderTitles = std::move(titles); }
    // Made only where no library has a playlist or a folder of its titles
    // when the save begins (#461). The person answered a clash with the
    // names the stick had when the folder was looked at. Asked in
    // refusalBeforeSave(), under the save's lock and before its undo copy,
    // so a node there refuses the save with nothing written and the batch
    // still staged; asked again in beforeSave() of the same trees, a guard
    // for a save that did not ask first, which fails the save before its
    // first write. The stick's playlist trees are read once per save for
    // every such playlist of it.
    void mustBeNew() { m_mustBeNew = true; }
    bool madeOnlyIfNew() const { return m_mustBeNew; }
    QString refusalBeforeSave(SaveContext &ctx) override;
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return m_mustBeNew; }

    static QString idFor(const std::string &playlist);
    // The id the track import's create of `playlist` has (stageForImport).
    static QString importIdFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    int unitsWritten() const override { return m_countsAsUnit ? 1 : 0; }
    QString verb() const override;
    QStringList playlistNamesMade() const override { return {QString::fromStdString(m_playlist)}; }
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    AtTheEnd atTheEnd(SaveContext &ctx, const QStringList &notReached) override;
    bool notesWhyLeftAlone() const override { return m_saidWhyNotMade; }
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    QStringList m_libraries;
    int m_itemCountHint = 1;
    bool m_saidWhyNotMade = false;
    QString m_unitKey;
    bool m_countsAsUnit = true;
    bool m_forImport = false;
    std::vector<std::string> m_folderTitles;
    bool m_mustBeNew = false;
    QString m_notNewRefusal;  // beforeSave()'s finding
    // Why a playlist made only if new cannot be made now, empty when it
    // can; worded for a batch still staged, or for a save under way.
    QString notNewNow(SaveContext &ctx, bool stagedStill) const;
};

// Deletes a playlist from every library on the stick named, each through
// its own writer, the way rekordbox does it (#62). Tracks stay. A library
// where the node at that path is a folder (rekordbox, OneLibrary), or one
// holding other playlists (an Engine playlist with others inside), is left
// alone: a delete there would take everything below it along. The log and
// the save's summary say so; nothing deleted anywhere is a skip. Staged from Browse, whose editor
// is "addcue", and from Library Health's Playlists check, whose session
// belongs to "library-health": a session refuses a change of another
// owner than the batch's, so the stager says whose it is. A page that
// stages it among many changes of its own (Sync after Rekordbox Export)
// gives the save's item count and its own backup label: the first change
// of a save to write a library decides how its write session works and
// under which label its backups are filed.
class DeletePlaylistChange : public PendingChange
{
public:
    DeletePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries,
                         QString owner = QStringLiteral("addcue"), int itemCountHint = 1,
                         std::string label = "playlist-delete");

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }
    QStringList playlistNamesRemoved() const override { return {QString::fromStdString(m_playlist)}; }

    // The libraries the stager left out for what the node at the path is
    // there, a folder or a playlist holding others: the save's summary
    // says so once the save lands, as for those apply() finds itself.
    // `others`: there it is another playlist that only reads the same.
    void sayLeftAlone(QStringList folders, QStringList holdingOthers, QStringList others = {})
    {
        m_leftOutFolders = std::move(folders);
        m_leftOutHolding = std::move(holdingOthers);
        m_leftOutOthers = std::move(others);
    }

    // Only the playlist of these titles: a library where the node at the
    // path has others by the time of the save is left alone, and said
    // (#324). Without this, a path with a "/" in several libraries is
    // refused at Save; in one library, whatever the path finds is deleted.
    void onlyOf(std::optional<domain::PlaylistPath> path) { m_path = std::move(path); }

    // Staged as part of a folder's delete: refused, before the save writes
    // anything, when the folder is no longer as the user saw it.
    void guardFolder(std::shared_ptr<const FolderDeleteGuard> guard) { m_guard = std::move(guard); }
    void beforeSave(SaveContext &ctx) override;

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    QStringList m_libraries;
    QString m_owner;
    int m_itemCountHint = 1;
    std::string m_label;
    QStringList m_leftOutFolders;
    QStringList m_leftOutHolding;
    QStringList m_leftOutOthers;
    std::optional<domain::PlaylistPath> m_path;
    std::shared_ptr<const FolderDeleteGuard> m_guard;
    QString m_guardRefusal;
};

// Puts one file at the end of a playlist in every library on the stick
// named, by path: an export.pdb entry appended as rekordbox does, a
// OneLibrary row after the last, an Engine entry linked last. A library
// whose playlist already holds the file, or that has no row for the file
// (an Engine-only track has no export.pdb row), is left alone and the log
// says so, as is an export.pdb or OneLibrary whose node at that path is a
// folder (an entry against it is a row no player reads; the save's summary
// says that one too); nothing added anywhere is a skip. The playlist may be one a
// CreatePlaylistChange staged before it makes in the same save. Given a
// place, each library that took the entry then has it moved there the way
// MoveInPlaylistChange writes a move: one change for a track dropped
// between two rows, not an add and a move.
class AddToPlaylistChange : public PendingChange
{
public:
    // toIndex: the place the entry takes in the playlist after the add,
    // from 0, clamped to the end; none, at the end. Same id either way, so
    // a placed add and a plain one for the same file replace each other.
    AddToPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath, QString title,
                        QStringList libraries, std::optional<int> toIndex = std::nullopt);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    int unitsWritten() const override { return m_countsAsUnit ? 1 : 0; }
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    // Its import was left out, or a row may mean another file (#479).
    bool notesWhyLeftAlone() const override { return true; }
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }
    // The import stages its adds in one batch with what places them.
    bool restagedGoesLast() const override { return !m_forImport; }

    // The playlist an add of this save was to put the file into, and could in
    // no library: gone since it was staged, say. Who put the track there did
    // not mean to delete it (#587). Not `except`, whose tracks are deleted,
    // and none that this save deletes itself. For the delete of a
    // playlist's tracks, once each other edit had its turn: it says of the
    // track what there is to say, the add and the removal of a move don't.
    struct NotTaken
    {
        std::string playlist;
        bool gone = false;  // it is not on the stick any more
    };
    static std::optional<NotTaken> notTakenBy(SaveContext &ctx, const std::string &filePath, const std::string &except);

    std::optional<int> toIndex() const { return m_toIndex; }
    const std::string &playlist() const { return m_playlist; }
    const std::string &filePath() const { return m_filePath; }
    bool stagedForImport() const { return m_forImport; }

    // Makes this entry one unit with the changes that carry `key` (see
    // PendingChange::unitKeys): a track imported in the same save and
    // put into its playlist is not left imported and unlisted by a
    // cancel between the two.
    void tieTo(const QString &key) { m_unitKey = key; }
    // And one unit with the playlist made for it in the same save (#461:
    // the import's playlists made before its first track), so that a
    // cancel never lets the entry land without the playlist.
    void alsoTieTo(const QString &key) { m_playlistKey = key; }
    QStringList unitKeys() const override;
    // Staged by the track import: an id of its own, as
    // CreatePlaylistChange::stageForImport() says. Both may stand in one
    // save: a file the playlist holds by its turn is not added again.
    void stageForImport() { m_forImport = true; }
    // Beside tracks imported in the same save, which its summary counts.
    void notAUnit() { m_countsAsUnit = false; }
    // The libraries the stager left out because the node at the path is
    // a folder there: the save's summary says so once the save lands.
    void sayLeftAlone(QStringList folders) { m_leftOutFolders = std::move(folders); }
    // Finds the playlist in each library by these titles (from the top
    // level down, spelling the path) rather than by the path: a title may
    // hold a "/", and another playlist may read as the same path (#347).
    // Not with a toIndex: placing goes by path.
    void findByTitles(std::vector<std::string> titles)
    {
        Q_ASSERT_X(!m_toIndex, "AddToPlaylistChange::findByTitles", "placing at a toIndex goes by path");
        m_titles = std::move(titles);
    }
    // With findByTitles: `library` spells the playlist its own way, its
    // accent stored otherwise (#512), and finds it by these titles. One
    // change for the track all the same: one unit, counted once.
    void findByTitlesIn(const QString &library, std::vector<std::string> titles)
    {
        Q_ASSERT_X(!m_toIndex, "AddToPlaylistChange::findByTitlesIn", "placing at a toIndex goes by path");
        m_titlesIn[library] = std::move(titles);
    }
    // Leaves a library alone where the path is another playlist by now.
    void onlyOf(OnlyPlaylist only) { m_only = std::move(only); }

    // The library Browse showed the playlist in as it was edited
    // ("rekordbox", "onelibrary", "engine"): after the save's last edit of
    // the playlist every other library edited has it in the order of the
    // one that edit names, whole (followShownOrder() in the .cpp). Empty:
    // each keeps its own.
    void shownIn(QString format) { m_shownIn = std::move(format); }
    bool ordersPlaylist() const override { return !m_shownIn.isEmpty(); }
    // #410: the last apply() added the file nowhere because the playlist
    // held it already, in every library that has a row for it.
    bool foundDone() const override { return m_foundInPlaylist; }
    // ...and the order of the library it was made in written to the
    // others on the way (followShownOrder() in the .cpp).
    bool onlyReordered() const override { return m_foundInPlaylist && m_reordered; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    QStringList m_libraries;
    std::optional<int> m_toIndex;
    QString m_unitKey;
    QString m_playlistKey;
    bool m_countsAsUnit = true;
    bool m_forImport = false;
    // The last apply() had no row to add: the import was left out.
    bool m_importLeftOut = false;
    QStringList m_leftOutFolders;
    std::vector<std::string> m_titles;
    std::map<QString, std::vector<std::string>> m_titlesIn;
    // The titles and the path `library` finds the playlist by.
    const std::vector<std::string> &titlesIn(const QString &library) const;
    std::string playlistIn(const QString &library) const;
    OnlyPlaylist m_only;
    QString m_shownIn;
    bool m_foundInPlaylist = false;
    bool m_reordered = false;
};

// Takes one file out of a playlist in every library on the stick that has
// both, by path: export.pdb's entries rewritten as rekordbox does, the
// OneLibrary rows renumbered, the Engine entry unlinked. A library whose
// playlist does not hold the file is left alone. Half of a move
// (moveWith()), only where the file is in the other playlist by then.
class RemoveFromPlaylistChange : public PendingChange
{
public:
    RemoveFromPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath,
                             QString title, QStringList libraries);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override { return true; }  // a row that may mean another file (#479)
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }
    bool restagedGoesLast() const override { return true; }
    // Makes this half of a move to `playlist`, the other half being the add
    // `addId`: one unit with it, and applied only in the libraries where
    // that add left the file in the playlist in the same save. To be
    // staged behind it.
    void moveWith(QString addId, QString playlist)
    {
        m_addId = std::move(addId);
        m_moveTo = std::move(playlist);
    }
    QStringList unitKeys() const override;
    // Leaves a library alone where the path is another playlist by now.
    void onlyOf(OnlyPlaylist only) { m_only = std::move(only); }

    // The library Browse showed the playlist in as it was edited
    // ("rekordbox", "onelibrary", "engine"): after the save's last edit of
    // the playlist every other library edited has it in the order of the
    // one that edit names, whole (followShownOrder() in the .cpp). Empty:
    // each keeps its own.
    void shownIn(QString format) { m_shownIn = std::move(format); }
    bool ordersPlaylist() const override { return !m_shownIn.isEmpty(); }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    QStringList m_libraries;
    OnlyPlaylist m_only;
    QString m_shownIn;
    QString m_addId;
    QString m_moveTo;
};

// Moves one file within a playlist to `toIndex` (from 0, its place in
// the playlist after the move, as Browse shows it) in every library on the
// stick named, each the way its own software writes an order: export.pdb's
// entries rewritten from entry_index 1 as rekordbox does, the OneLibrary
// rows numbered from 1 again, the Engine entry relinked in its chain. An
// index past the end of a library's copy puts the file last there. A
// library whose playlist does not hold the file, or holds it more than
// once (which copy moves would be a guess), is left alone and the log says
// why; nothing moved anywhere is a skip.
class MoveInPlaylistChange : public PendingChange
{
public:
    MoveInPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath,
                         QString title, int toIndex, QStringList libraries);

    static QString idFor(const std::string &playlist, const std::string &filePath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override { return true; }  // a row that may mean another file (#479)
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }
    bool restagedGoesLast() const override { return true; }

    int toIndex() const { return m_toIndex; }
    // Leaves a library alone where the path is another playlist by now.
    void onlyOf(OnlyPlaylist only) { m_only = std::move(only); }

    // The library Browse showed the playlist in as it was edited
    // ("rekordbox", "onelibrary", "engine"): after the save's last edit of
    // the playlist every other library edited has it in the order of the
    // one that edit names, whole (followShownOrder() in the .cpp). Empty:
    // each keeps its own.
    void shownIn(QString format) { m_shownIn = std::move(format); }
    bool ordersPlaylist() const override { return !m_shownIn.isEmpty(); }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_filePath;
    QString m_title;
    int m_toIndex = 0;
    QStringList m_libraries;
    OnlyPlaylist m_only;
    QString m_shownIn;
};

// The one playlist export.pdb has at `path` ("Folder/List"), which is not
// a folder; nothing when it has none, or a folder, there. Throws when
// several rows spell the path. For a caller rehearsing playlist entries
// on a writer of its own (ImportRehearsal).
std::optional<std::uint32_t> pdbPlaylistAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path);
// How many of export.pdb's playlists and folders spell `path`: more than
// one means an edit would have to guess which.
std::size_t pdbPlaylistCountAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path);

// #361, for Library Health's Align: one node of a Pioneer playlist tree
// (export.pdb's or OneLibrary's), as pioneerTreeOf() copies it.
struct PioneerPlaylistNode
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    bool isFolder = false;
    std::string name;
};

template<typename Node>
std::vector<PioneerPlaylistNode> pioneerTreeOf(const std::vector<Node> &tree)
{
    std::vector<PioneerPlaylistNode> nodes;
    nodes.reserve(tree.size());
    for (const auto &node : tree) {
        nodes.push_back({static_cast<std::int64_t>(node.id), static_cast<std::int64_t>(node.parentId), node.isFolder,
                         node.name});
    }
    return nodes;
}

// The titles, top level first, of the node spelling `path`, by the
// tree's own parent links (#324); none when there is none.
std::vector<std::string> pioneerTitlesAt(const std::vector<PioneerPlaylistNode> &tree, const std::string &path);
// Whether the node spelling `path` is a folder.
bool pioneerFolderAt(const std::vector<PioneerPlaylistNode> &tree, const std::string &path);

// The "<name> tracks" playlist Seabass paired with the one folder of
// `format` ("rekordbox" or "onelibrary") at `folderPath`: it holds the
// own tracks of the Engine playlist that folder stands for. Its id and
// its path; nothing when the path is no folder or the folder is paired
// with no child Seabass can show is still its own: named "<folder>
// tracks", or renamed in a folder still at Engine's playlist path and
// holding only tracks of the Engine playlist at `enginePath` (`filesOf`
// gives a Pioneer playlist's files by its id; without it a renamed child
// is never shown to be the one, #392). Throws, saying what happened, why
// and what next, when the list of pairs cannot be read.
struct PioneerTracksChild
{
    std::int64_t id = 0;
    std::string path;
};
std::optional<PioneerTracksChild> pioneerTracksChildAt(
    SaveContext &ctx, const QString &pioneerRoot, const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
    const std::string &folderPath, const QString &enginePath,
    const std::function<std::vector<std::string>(std::int64_t)> &filesOf);
// Whether every one of `files` (none is no) is a track of the Engine
// playlist `engineId`, read before this change writes Engine: through the
// save's Engine session when one is open, else from the stick's read copy
// (never opening a session, which would back m.db up for nothing).
bool onlyEngineTracksBeforeWrite(SaveContext &ctx, const QString &enginePath, std::int64_t engineId,
                                 const std::vector<std::string> &files);
// The paired child of `format`'s folder at `folderPath`, decided once,
// before the first write, for the Engine playlist `engineId` the change
// writes (as it is before this change writes it): `child` when Seabass
// can show it is the one (pioneerTracksChildAt()'s rule, its tracks
// through `filesOf` and `onlyEngineFiles`); `refusal` when the child is
// still in the folder but cannot be shown to be it (renamed, its pairing
// gone or stale, #392), its sentence ending in `outcome`; neither when the
// folder has no pairing or its child left the folder.
struct PioneerTracksChildPlan
{
    std::optional<PioneerTracksChild> child;
    QString refusal;
};
PioneerTracksChildPlan planPioneerTracksChild(
    SaveContext &ctx, const QString &pioneerRoot, const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
    const std::string &folderPath, std::int64_t engineId,
    const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
    const std::function<bool(const std::vector<std::string> &)> &onlyEngineFiles, const QString &outcome);
// The files of export.pdb's playlist `playlistId`, absolute on the stick,
// in its order; "" for a row with no track behind it.
std::vector<std::string> pdbPlaylistFiles(const infrastructure::rekordbox::PdbRowWriter &rows,
                                          const std::string &stickRoot, std::uint32_t playlistId);
// The same for OneLibrary's playlist `playlistId`.
std::vector<std::string> oneLibraryPlaylistFiles(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                                 const std::string &stickRoot, std::int64_t playlistId);
// Whether the playlist of `format` at `path` is such a child: what Engine
// holds as the folder's playlist, never a playlist of its own there.
bool isPioneerTracksChildPath(SaveContext &ctx, const QString &pioneerRoot, const std::string &format,
                              const std::vector<PioneerPlaylistNode> &tree, const std::string &path);
// #411: the same for a child that was renamed, by the scan's rule
// (domain::judgeRenamedTracksChild()): `own`, or `refusal` when `path` is
// one the conflict over such a child stands for, or its folder's; neither
// for any other playlist. Read before the first
// write; `filesOf` gives a playlist's files by its id. `makesInEngine`: the
// follow would make `path` in Engine.
struct RenamedTracksChildAt
{
    bool own = false;
    QString refusal;
};
RenamedTracksChildAt renamedTracksChildAt(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                                          const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
                                          const std::string &path,
                                          const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
                                          bool makesInEngine);
// The Pioneer libraries where following a reference for the playlist
// `titles` (from the top level down) fills a folder's "<name> tracks"
// playlist rather than a playlist of that name (#361), as the change
// decides it: those `alignments` create the playlist in, where the
// library has a folder there, or nothing there while Engine's playlist
// holds playlists. `trees`: each library's tree (playlistPathsIn), by
// format. For the page to say before Save what will be made.
std::vector<std::string> pioneerTracksChildFormats(const std::vector<domain::PlaylistAlignment> &alignments,
                                                   const std::vector<std::string> &titles,
                                                   const std::map<std::string, PlaylistPathsRead> &trees);

// Why makePioneerTracksChildren() cannot make the "<name> tracks" playlist
// of the folder at `path` in `format`: it already holds a playlist of that
// name that Seabass did not make. Empty when it can. Asked before the
// first write; writes nothing.
QString pioneerTracksChildRefusal(SaveContext &ctx, const QString &pioneerRoot, const std::string &format,
                                  const std::vector<PioneerPlaylistNode> &tree, const std::string &path);
// What makePioneerTracksChildren() found or made in one library.
struct PioneerTracksChildMade
{
    std::int64_t id = 0;
    bool made = false;
};
// The "<name> tracks" playlist of the folder `titles` names, in each of
// `formats` ("rekordbox", "onelibrary"), for the own tracks of the Engine
// playlist `engineId` (#361): the one paired with it, or one made now,
// first in the folder, and paired; the folder itself, and those above it,
// made where missing. A paired one deleted on the Pioneer side is made
// again: for a caller the DJ asked to match Engine's playlist, never for
// an add. A renamed child is told by its tracks: all of them in the
// Engine playlist at `enginePath` as it is now, or among `engineFiles`
// (as `fileKey` spells them), the files this save puts into it (#392).
// The pairs are written when the save is committed, so the change must
// have the pairing file in its undo copy (pioneerTracksChildrenBackup()).
// Throws, saying why.
std::map<std::string, PioneerTracksChildMade> makePioneerTracksChildren(
    SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath, const std::vector<std::string> &formats,
    const std::vector<std::string> &titles, std::int64_t engineId, const std::set<std::string> &engineFiles,
    const std::function<std::string(const std::string &)> &fileKey, int itemCountHint, const char *label);
BackupTarget pioneerTracksChildrenBackup(const QString &pioneerRoot, const char *label);
// The folder a playlist of `titles` (from the top level down) goes into,
// each folder above it that export.pdb lacks made, last in its level: its
// id, 0 for the top level. Each folder is found by its parent and its own
// title (which may hold a "/"). Throws when a node on the way is a
// playlist, or when a folder holds that title twice.
// onlyLook: makes none, and only refuses.
std::uint32_t pdbMakeFolders(infrastructure::rekordbox::PdbRowWriter &rows, const std::vector<std::string> &titles,
                             bool onlyLook = false);

// Moves a run of files already in a playlist to one place, in the order
// given, in every library on the stick named: what a batch of imported
// tracks dropped between two rows needs after each was added at the end.
// One rewrite of the playlist per library, however many files: placing
// each as it is added (AddToPlaylistChange's toIndex) rewrites
// export.pdb's entries of the whole playlist once per file. A library
// whose playlist does not hold every one of the files exactly once is
// left alone and the log says so; nothing moved anywhere is a skip.
class PlaceInPlaylistChange : public PendingChange
{
public:
    // toIndex: where the first file goes once the run is taken out of
    // the playlist, from 0, clamped to the end.
    PlaceInPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::vector<std::string> files,
                          int toIndex, QStringList libraries);

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override { return true; }  // a row that may mean another file (#479)
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }

    int toIndex() const { return m_toIndex; }
    const std::vector<std::string> &files() const { return m_files; }
    // `file` is no longer of the run (the track import's "Don't import"
    // for one track): the rest are moved without it. Not while a save
    // writes. False, nothing changed, when it is the last of the run,
    // which is then taken back whole instead.
    bool leaveOut(const std::string &file);
    // Leaves a library alone where the path is another playlist by now.
    void onlyOf(OnlyPlaylist only) { m_only = std::move(only); }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::vector<std::string> m_files;
    int m_toIndex = 0;
    QStringList m_libraries;
    OnlyPlaylist m_only;
};

// `order` with the ids of `run` taken out and put back together at
// `toIndex` (counted in what is left, clamped to its end), in `run`'s
// order. Nothing when `order` does not hold each of them exactly once, or
// `run` names one twice.
template<typename Id>
std::optional<std::vector<Id>> orderWithRunAt(const std::vector<Id> &order, const std::vector<Id> &run, int toIndex)
{
    for (size_t i = 0; i < run.size(); ++i) {
        if (std::count(order.begin(), order.end(), run[i]) != 1 || std::count(run.begin(), run.end(), run[i]) != 1) {
            return std::nullopt;
        }
    }
    std::vector<Id> rest;
    for (const Id &id : order) {
        if (std::find(run.begin(), run.end(), id) == run.end()) {
            rest.push_back(id);
        }
    }
    const size_t to = std::min(static_cast<size_t>(std::max(toIndex, 0)), rest.size());
    rest.insert(rest.begin() + static_cast<std::ptrdiff_t>(to), run.begin(), run.end());
    return rest;
}

// The same order by single moves (MoveInPlaylistChange), made one after
// another: for each of `run` the place it takes, from 0, or -1 for one that
// is there by then. Nothing where orderWithRunAt() has none.
template<typename Id>
std::optional<std::vector<int>> placesForRunAt(std::vector<Id> order, const std::vector<Id> &run, int toIndex)
{
    const auto wanted = orderWithRunAt(order, run, toIndex);
    if (!wanted || run.empty()) {
        return std::nullopt;
    }
    const auto first = std::find(wanted->begin(), wanted->end(), run.front());
    const auto behind = first + static_cast<std::ptrdiff_t>(run.size());
    std::vector<int> places;
    for (size_t i = 0; i < run.size(); ++i) {
        const auto from = std::find(order.begin(), order.end(), run[i]) - order.begin();
        order.erase(order.begin() + from);
        // Behind the one before it; the first, before what follows the run.
        // Those still to come may stand in between: their turn takes them out.
        const auto to = i > 0 ? std::find(order.begin(), order.end(), run[i - 1]) - order.begin() + 1
            : behind == wanted->end() ? static_cast<std::ptrdiff_t>(order.size())
                                      : std::find(order.begin(), order.end(), *behind) - order.begin();
        order.insert(order.begin() + to, run[i]);
        places.push_back(to == from ? -1 : static_cast<int>(to));
    }
    return places;
}

// A place staged in a playlist, as the list shows it until Save: `id` taken
// out of the order the edits before it left and put at `toIndex` of what is
// left (-1: last). `added`: the place an add carries, which is the add's
// and stays when the track is moved after it; a track that was not in the
// order comes into it there.
template<typename Id>
struct StagedPlace
{
    Id id;
    int toIndex = -1;
    bool added = false;
};

// `order` after `places`, one after another; without the moves of
// `movedAgain`, which are to be staged anew.
template<typename Id>
std::vector<Id> orderAfter(std::vector<Id> order, const std::vector<StagedPlace<Id>> &places,
                           const std::set<Id> &movedAgain = {})
{
    for (const StagedPlace<Id> &place : places) {
        const auto at = std::find(order.begin(), order.end(), place.id);
        if (!place.added && (at == order.end() || movedAgain.count(place.id) > 0)) {
            continue;
        }
        if (at != order.end()) {
            order.erase(at);
        }
        const size_t to = place.toIndex < 0 ? order.size() : std::min(static_cast<size_t>(place.toIndex), order.size());
        order.insert(order.begin() + static_cast<std::ptrdiff_t>(to), place.id);
    }
    return order;
}

// The moves to stage that put `run` together before `next` (none: at the
// end) of the list as shown, `order` after `staged`; every other row stays
// where it is shown. They replace the moves staged for the same rows. The
// moves staged since were counted with those in place, so where the rest
// would come out in another order without them, the other rows staged are
// staged again too: those not in `run`. -1: that row needs no move. Empty
// when `run` cannot be placed.
template<typename Id>
std::vector<StagedPlace<Id>> movesPutting(const std::vector<Id> &order, const std::vector<StagedPlace<Id>> &staged,
                                          const std::vector<Id> &run, const std::optional<Id> &next)
{
    const std::vector<Id> shown = orderAfter(order, staged);
    const auto placeIn = [&](const std::vector<Id> &rows) {
        int place = 0;
        for (const Id &id : rows) {
            if (next && id == *next) {
                break;
            }
            place += std::find(run.begin(), run.end(), id) == run.end() ? 1 : 0;
        }
        return place;
    };
    const auto wanted = orderWithRunAt(shown, run, placeIn(shown));
    if (!wanted || run.empty()) {
        return {};
    }
    std::set<Id> again(run.begin(), run.end());
    std::vector<Id> now;
    // Whether the rows not staged again are in the order wanted.
    const auto restIsRight = [&] {
        now = orderAfter(order, staged, again);
        const auto rest = [&](std::vector<Id> rows) {
            std::erase_if(rows, [&](const Id &id) { return again.count(id) > 0; });
            return rows;
        };
        return rest(now) == rest(*wanted);
    };
    std::vector<StagedPlace<Id>> moves;
    if (restIsRight()) {
        const auto places = placesForRunAt(now, run, placeIn(now));
        for (size_t i = 0; places && i < run.size(); ++i) {
            moves.push_back({run[i], (*places)[i]});
        }
        return moves;
    }
    // Rows without a staged place are always in the order they had: with
    // all the others staged again the rest is right.
    for (const bool added : {false, true}) {
        for (const StagedPlace<Id> &place : staged) {
            if (place.added == added && std::find(shown.begin(), shown.end(), place.id) != shown.end()) {
                again.insert(place.id);
            }
        }
        if (restIsRight()) {
            break;
        }
    }
    // Each behind the row before it, from the top.
    for (auto row = wanted->begin(); row != wanted->end(); ++row) {
        if (again.count(*row) == 0) {
            continue;
        }
        const auto at = std::find(now.begin(), now.end(), *row);
        const auto from = at - now.begin();
        now.erase(at);
        const auto to = row == wanted->begin() ? std::ptrdiff_t{0}
                                               : std::find(now.begin(), now.end(), *(row - 1)) - now.begin() + 1;
        now.insert(now.begin() + to, *row);
        moves.push_back({*row, to == from ? -1 : static_cast<int>(to)});
    }
    return moves;
}

// One row of a library's playlist while a save runs. `out`: this save took
// it out. The list Browse shows keeps such a row at its place until Save,
// and every place staged is counted with it, whether its removal was staged
// before or after, or is taken back later. So Save counts it too.
struct CountedRow
{
    std::int64_t id = 0;
    bool out = false;
};
// `held`, the playlist as the library has it now, with the rows `known` has
// as taken out, each behind the row it stood behind. One it holds again is
// where it is now.
std::vector<CountedRow> countedRows(const std::vector<CountedRow> &known, const std::vector<std::int64_t> &held);
// The row of `file` (one the playlist holds before one taken out) put at
// `toIndex` of the others, past their end last. A track listed twice counts
// once, by its first row, as the list shows it. Whether anything moved.
bool placeCounted(std::vector<CountedRow> &rows, const std::set<std::int64_t> &file, int toIndex);

// Renames a playlist (the last segment of its path; the folders above it
// stay, and an Engine playlist's children follow it) in every library on
// the stick named, each through its own writer: export.pdb's level
// rewritten as rekordbox writes a level, OneLibrary's playlist row
// renamed, Engine's title. Every library is checked before the first
// write (#331), each at the new path worked out from its own tree: one
// with no playlist at the old path, or where the new path is the old one,
// has nothing to do; one with two playlists at the old path, one at the
// new path already, or (Engine) smart playlists filed under the old path
// refuses the whole rename, and nothing is written anywhere. A refusal is
// the change's failure, with a text naming the playlist and why, so the
// whole save goes back, unrelated changes in it included (as a create or
// delete that refuses does). A rekordbox or OneLibrary library where the
// node at the old path is a folder is left alone (the save's summary says
// so), and so is one where the path has other `titles` than the playlist
// renamed: a top-level "A/B" is not B in the folder A (#324; with none
// given the path alone decides). Nothing renamed anywhere is a skip. A throw while writing (Engine
// refusing a child's new spelling, say) fails the change too, and the
// save loop takes back what was written. A name that is empty
// (trimmed), or holds "/" or ";", fails.
class RenamePlaylistChange : public PendingChange
{
public:
    RenamePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string newName,
                         QStringList libraries, std::vector<std::string> titles = {});

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    // The playlist by the path it has before the save: one playlist edit.
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override { return true; }
    // The libraries the stager left out because the node at the old path
    // is a folder there, or another playlist of the same spelling: the
    // save's summary says so once the save lands.
    void sayLeftAlone(QStringList folders, QStringList others)
    {
        m_leftOutFolders = std::move(folders);
        m_leftOutOthers = std::move(others);
    }
    // Its old name: the new one is the editor's to check, as it stages.
    QStringList playlistNamesRemoved() const override { return {QString::fromStdString(m_playlist)}; }
    QStringList playlistNamesMade() const override;
    // The stager found others inside it, in Engine.
    void holdsOthers(bool holds) { m_holdsOthers = holds; }
    bool takesPlaylistsInsideAlong() const override { return m_folder || m_holdsOthers; }

protected:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_newName;
    QStringList m_libraries;
    QStringList m_leftOutFolders;
    QStringList m_leftOutOthers;
    std::vector<std::string> m_titles;
    // RenameFolderChange: the node renamed in rekordbox and OneLibrary is
    // a folder, and a playlist of that path there is the one left alone.
    bool m_folder = false;
    bool m_holdsOthers = false;
};

// Renames a folder, found by its titles from the top level (#405): a
// folder in rekordbox and OneLibrary, in Engine the playlist that holds
// the others. What it holds goes along in every library. The playlist
// rename with the kinds turned round: a library where the node at the
// path is a playlist leaves it alone (the save's summary says so);
// everything else, the checks before the first write and the refusals
// included, is RenamePlaylistChange's.
class RenameFolderChange : public RenamePlaylistChange
{
public:
    RenameFolderChange(QString pioneerRoot, QString enginePath, std::vector<std::string> titles, std::string newName,
                       QStringList libraries);

    static QString idFor(const std::string &folder);

    QString id() const override;
    QString description() const override;
    QString unit() const override;
};

// Moves a playlist or folder (everything under it goes along) into a
// folder or to the top level, before a named sibling or last; the same
// parent is a reorder. Named by titles from the top level down (#347):
// `playlist` the node, `parent` the target folder (empty: the top level),
// `before` the sibling it lands before (empty: last). Each library on the
// stick named is written through its own writer: export.pdb's two levels
// rewritten sort_order 0 on, OneLibrary's playlist_id_parent and both
// levels' sequenceNo, Engine's parentListId and nextListId chains. Every
// library is checked before the first write (#331). A library without
// the playlist is left alone (logged). Refused for the whole move, with
// nothing written anywhere: two nodes of one of these titles, a target
// that is missing, is no folder, or is the node or lies inside it; a
// sibling of the node's title in the target; a `before` the target lacks;
// (Engine) smart playlists filed under a node that changes parent.
// Engine has no folder type: a target holding tracks is refused (a
// playlist, or a mix of tracks and playlists Seabass leaves as it is);
// an empty childless one is what rekordbox or OneLibrary on the stick
// call it, and on Engine alone it is undecided, so it takes the move.
// No library having the playlist fails, so nothing staged after it runs;
// in its place already everywhere is a skip.
class MovePlaylistChange : public PendingChange
{
public:
    MovePlaylistChange(QString pioneerRoot, QString enginePath, std::vector<std::string> playlist,
                       std::vector<std::string> parent, std::string before, QStringList libraries,
                       int staging = 0);

    // `staging` above 0 tells apart moves of one node staged one after
    // another (moves stack): each keeps its own id.
    static QString idFor(const std::vector<std::string> &playlist, int staging = 0);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool sharesHeldWrites() const override { return true; }
    bool reshapesPlaylistTree() const override { return true; }
    QStringList playlistNamesReliedOn() const override;
    QStringList playlistNamesMade() const override;
    QStringList playlistFoldersMoved() const override { return m_isFolder ? playlistNamesMade() : QStringList{}; }
    // The playlist moved, by its titles as staged (Browse's staging checks).
    const std::vector<std::string> &playlistTitles() const { return m_playlist; }
    // What is moved is a folder, as the stick was read.
    void movesFolder(bool folder) { m_isFolder = folder; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<std::string> m_playlist;
    std::vector<std::string> m_parent;
    std::string m_before;
    QStringList m_libraries;
    int m_staging = 0;
    bool m_isFolder = false;
};

// #421. Library Health: a playlist the libraries have in different folders
// goes, in every other library, where `reference` has it. By Browse's own
// move (MovePlaylistChange), the folder it goes into made first in a
// library that had none when the stick was checked. Everything is read
// again before the first write: with the playlist or that folder moved,
// renamed or gone since, or another one of its name at the place, nothing
// is written, and the save's summary says so.
class SettleMovedPlaylistChange : public PendingChange
{
public:
    SettleMovedPlaylistChange(QString pioneerRoot, QString enginePath, MovedPlaylist playlist, std::string reference);

    // `playlist`: the name of Library Health's row.
    static QString idFor(const std::string &playlist);
    // That name: its path in Engine.
    static std::string nameOf(const MovedPlaylist &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool sharesHeldWrites() const override { return true; }
    bool reshapesPlaylistTree() const override { return true; }
    QStringList playlistNamesReliedOn() const override;
    QStringList playlistNamesMade() const override;
    bool notesWhyLeftAlone() const override { return true; }

private:
    // The libraries that have it somewhere else than `reference`.
    QStringList libraries() const;
    const std::vector<std::string> &target() const { return m_playlist.places.at(m_reference); }

    QString m_pioneerRoot;
    QString m_enginePath;
    MovedPlaylist m_playlist;
    std::string m_reference;
};

// Puts the children of one folder (or of the top level) into the order
// Browse shows them in, in every library on the stick (#384). Named by
// titles from the top level down, never by a spelled path: `folder` the
// folder (empty: the top level), `order` its children's own titles in
// the order shown, `dragged` the row the person dragged (for the
// summary). Each library finds the folder by its titles and reads its
// children in its own order (rekordbox sort_order, OneLibrary
// sequenceNo, Engine's nextListId chain); the new order is
// domain::orderFollowing(order, those titles), so a child the order
// lacks (one library's own playlist, a hidden row) stays right after the
// child it followed. Written through each library's writer: export.pdb's
// level rewritten sort_order 0 on, OneLibrary's sequenceNo from 0 in one
// transaction, Engine's chain relinked in one transaction.
//
// Every library is read before the first write. Two children of one
// title in the folder, in any library or in the order shown: no library
// is written (no partial order), and the summary says why. A library
// that cannot take the order keeps its own, with a summary note, and the
// save does not fail for it: no such folder there, the node is a
// playlist there, or (Engine) the folder's links are damaged. A write
// that throws fails the change, and the save takes back what it wrote.
// Written nowhere (every library in that order already) is a skip.
// One per folder: staged again, it replaces the earlier order and goes
// behind everything staged since.
class ReorderPlaylistsChange : public PendingChange
{
public:
    ReorderPlaylistsChange(QString pioneerRoot, QString enginePath, std::vector<std::string> folder,
                           std::vector<std::string> order, std::string dragged, QString shown, QStringList libraries);

    // "addcue:order-playlists:" and the folder's titles joined by
    // PlaylistFileSeparator: one change per folder.
    static QString idFor(const std::vector<std::string> &folder);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    // Left alone only with a note saying why (two of one title, no such
    // folder, a damaged Engine chain, a playlist where the folder was).
    bool notesWhyLeftAlone() const override { return true; }
    // The folder whose children move: one folder edit.
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }  // playlist tables only
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool sharesHeldWrites() const override { return true; }
    bool reshapesPlaylistTree() const override { return true; }
    bool restagedGoesLast() const override { return true; }
    // The folder, and each child's path in it.
    QStringList playlistNamesReliedOn() const override;

    const std::vector<std::string> &folder() const { return m_folder; }
    const std::vector<std::string> &order() const { return m_order; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<std::string> m_folder;
    std::vector<std::string> m_order;
    std::string m_dragged;
    QString m_shown;
    QStringList m_libraries;
};

// Creates an empty folder named `name` inside the folder `parent` (titles
// from the top level down, as a move names its target; empty: the top
// level), last there, in each library on the stick named: export.pdb and
// OneLibrary as a folder node, Engine (which has no folder type) as an
// empty playlist that turns into a folder once something is moved into
// it. The parent is checked as a move's target is: missing, two of its
// titles, or a playlist refuses the whole change; Engine's parent holding
// tracks is refused, an empty one is what rekordbox or OneLibrary call
// it, and on Engine alone it takes the folder. A library that already has
// a folder of that name there is left alone; one with a playlist of that
// name there refuses the whole change, nothing written. Engine's row of
// that name there: left alone when it holds only others, or is empty and
// rekordbox or OneLibrary has the folder; refused when it holds tracks,
// when there are two of them, and as a name clash when it is empty with
// no such folder beside it.
// A name that is empty (trimmed), or holds "/" or ";", fails. Created
// nowhere is a skip.
class CreateFolderChange : public PendingChange
{
public:
    CreateFolderChange(QString pioneerRoot, QString enginePath, std::string name, QStringList libraries,
                       std::vector<std::string> parent = {});

    // `path`: the new folder's titles joined by "/", parent first.
    static QString idFor(const std::string &path);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool sharesHeldWrites() const override { return true; }
    bool reshapesPlaylistTree() const override { return true; }
    // The new folder's path, and the folder it goes into.
    QStringList playlistNamesReliedOn() const override;
    QStringList playlistNamesMade() const override { return {QString::fromStdString(path())}; }

private:
    // The new folder's titles joined by "/", parent first.
    std::string path() const;

    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_name;
    QStringList m_libraries;
    std::vector<std::string> m_parent;
};

// Deletes an empty folder, found by its titles from the top level, in
// every library that has it. A tree change, after the save's other
// changes: the folder's playlists are deleted by DeletePlaylistChange in
// the save's first half, its subfolders by DeleteFolderChange staged
// deepest first, so it is empty when its turn comes. Still holding a
// playlist or folder then, it is refused in every library before any is
// written, and nothing of this change is written. An Engine row that
// lists tracks of its own is refused the same way: deleting it would
// take that track list along without asking. A library without the
// folder is left alone.
class DeleteFolderChange : public PendingChange
{
public:
    DeleteFolderChange(QString pioneerRoot, QString enginePath, std::vector<std::string> titles, QStringList libraries);

    // `path`: the folder's titles joined by "/", parent first.
    static QString idFor(const std::string &path);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    bool sharesHeldWrites() const override { return true; }
    bool reshapesPlaylistTree() const override { return true; }
    // The folder's path.
    QStringList playlistNamesReliedOn() const override;

    // Staged as part of a folder's delete (see DeletePlaylistChange).
    void guardFolder(std::shared_ptr<const FolderDeleteGuard> guard) { m_guard = std::move(guard); }
    void beforeSave(SaveContext &ctx) override;
    // The delete's root folder, once its playlists are deleted and it is
    // not: says so, and how to bring them back.
    QString leftByOtherEdits(const QStringList &stillPending) const override;

private:
    // Whether the playlists deleted with this folder are gone already:
    // what a refusal of it may no longer call "nothing changed".
    bool playlistsGone() const;

    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<std::string> m_titles;
    QStringList m_libraries;
    std::shared_ptr<const FolderDeleteGuard> m_guard;
    QString m_guardRefusal;
};

}  // namespace seabass::gui
