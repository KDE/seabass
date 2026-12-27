// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/track_metadata_probe.hpp"
#include "application/ports/track_tag_reader.hpp"
#include "domain/playlist_path.hpp"
#include "domain/track_import_plan.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Where an import goes: the stick as it is mounted now and the libraries
// it has.
struct ImportTarget
{
    QString stickRoot;
    // Empty for a library the stick does not have.
    QString pioneerRoot;
    QString enginePath;
    // "rekordbox", "onelibrary", "engine": every library on the stick.
    QStringList libraries;
    // Reads a file's cover for the libraries (ImportTrackChange::setCover).
    // Unset: imported tracks get no cover.
    CoverReader coverReader;
    // The tracks will be analysed before the save
    // (ImportTrackChange::setAnalysis): their rows are checked and
    // rehearsed with an analysis file's name in them.
    bool analysisPlanned = false;
    // For files that are tracks on another stick (#347, Export Playlist to
    // Another Stick): what that stick has for the file
    // (ImportTrackChange::setStickSource). Asked per source file; nullopt
    // for a file that is not one. Its fields stand over the file's tags,
    // its analysis file is checked and rehearsed for, and its cover is
    // read with pictureReader from the picture it names.
    std::function<std::optional<StickTrackSource>(const std::string &sourceFile)> stickSource;
    std::function<std::optional<CoverPictures>(const std::string &pictureFile)> pictureReader;
};

// The playlist the imported tracks go into, by its full path.
struct ImportPlaylist
{
    std::string path;
    // Made by the save when no library has it yet.
    bool create = false;
    // Where the first track goes, from 0; the rest follow it. None: at
    // the end.
    std::optional<int> atIndex;
    // Made by the save in each library that lacks it, whichever those are
    // (none, some, all), and the tracks go into it in every one: for a
    // playlist that stands for a fixed row of Browse (Own Recordings),
    // which the person never made by name and so may be missing from a
    // library a player or rekordbox left without it.
    bool createWhereMissing = false;
    // The playlist's titles from the top level down, when it is made
    // inside folders (#347): they spell `path` (a title may hold a "/"),
    // the playlist and each folder above it are found by them, never by
    // cutting `path`, and each folder a library lacks is made with it.
    // Empty: the playlist is found by `path`, and one made is made at the
    // top level.
    std::vector<std::string> titles;
    // One found by `path`: which playlist of that path is meant (#324).
    // A library where the path is another one refuses the import. None:
    // the one every library has there, refused when they differ.
    std::optional<domain::PlaylistPath> wanted;
    // The files that go into it, by source file as the plan has them, in
    // its own order (#461: a playlist file of the import). None: every
    // file staged, in the order offered.
    std::optional<std::vector<std::string>> sources;
    // With `create`: made only where no library has a playlist or folder
    // of its name, checked when it is staged and again by the save under
    // the stick's lock before it writes (#461: the person was asked about
    // the names the stick had when the folder was looked at, not since).
    bool mustBeNew = false;
    // Sources the person took out of this playlist, or out of the whole
    // import, while it waited (#461): left out of it, and said so.
    std::set<std::string> takenOut;
};

// A file that is imported, or on the stick, but not put into one of the
// playlists of the import, and why.
struct EntryLeftOut
{
    std::string playlist;
    std::string sourceFile;
    std::string why;
};

// A file the plan would import that is left out of the save, and why, in
// words for the person who offered it.
struct LeftOut
{
    std::string sourceFile;
    std::string why;
    // The file is on the stick and where it was asked to be (listed, and
    // in the playlist if one was named): left out because there was
    // nothing to do, not because something could not be done. A file on
    // the stick that could not be listed or put into the playlist is not
    // marked.
    bool onStick = false;
    // Its analysis file is damaged or cannot be read, and `why` does not
    // say that an export from rekordbox can bring it back.
    bool exportAgain = false;
    // Left out because the stick has no room for it (the plan's
    // DoesNotFit), with what it would have taken, as the plan counted it.
    bool noRoom = false;
    std::uint64_t needBytes = 0;
};

// What the stick's libraries say about an audio file that is on it.
struct OnStickTrack
{
    // The libraries with a row for the file, and those of them that
    // already list it in the playlist asked about.
    QStringList listedIn;
    QStringList inPlaylist;
    // Those with more than one row for it: a playlist change finds a
    // track by its file, and leaves a library alone where that is not
    // one row.
    QStringList severalRowsIn;
    QString title;
};

// `file`: absolute, as the plan's existingPath spells it. `playlist`: by
// its full path.
using OnStickLookup = std::function<OnStickTrack(const std::string &file, const std::string &playlist)>;

struct StagedImport
{
    // Why nothing at all is staged, in words for the person: the stick's
    // libraries are not the ones named, or the playlist cannot take the
    // tracks in every library. Empty otherwise.
    std::string refusal;
    // Something the person should know about what is staged (the tracks
    // go to the end of the playlist, not to the place asked for). Empty
    // otherwise.
    std::string note;
    // In save order: the playlist made first when it has to be, then per
    // file its import and its playlist entry at the end, then one move of
    // the whole run to the place asked for, when one was.
    std::vector<std::shared_ptr<PendingChange>> changes;
    // The source files that are staged, in order.
    std::vector<std::string> staged;
    // The source files that are on the stick already and are staged to
    // go into the playlist, in order. Nothing of them is copied.
    std::vector<std::string> addedToPlaylist;
    std::vector<LeftOut> leftOut;
    // The libraries the save makes the playlist in ("rekordbox", ...):
    // every one for `create`, those lacking it for `createWhereMissing`.
    QStringList createdIn;
    // The entries of the found playlists (#461) that are not made, by
    // playlist in their order. A file left out of the import entirely is
    // in `leftOut`, not here.
    std::vector<EntryLeftOut> entriesLeftOut;
    // The found playlists that are made or added to, by path.
    std::vector<std::string> playlistsWritten;
    // The found playlists that were to be made and are not, none of their
    // entries being able to go in (each is in entriesLeftOut), with why.
    struct PlaylistNotMade
    {
        std::string playlist;
        std::string why;
    };
    std::vector<PlaylistNotMade> playlistsNotMade;
};

// What to do about a file that is on the stick in no library and was not
// added (AlreadyOnStick, not inLibrary): offered as a copy of it, it is
// dragged from the stick instead; in a hidden folder it has to be copied out first.
std::string howToAddFromStick(const domain::ImportPlanEntry &entry);

// Turns the plan's Import entries into the changes of one save. For each
// file its tags and its audio properties are read from the computer, the
// one description is made (domain::describeImportedTrack), and what any
// library on the stick would refuse a row for is asked now
// (ImportTrackChange::rowRefusal): a failed change takes the whole save
// back, so a file a library cannot list is left out here, with its
// reason, instead of failing the save for the others.
//
// The batch is also rehearsed against the stick's export.pdb in memory
// (ImportRehearsal), row after row in save order, so a track whose row
// the file cannot take once the ones before it are in is left out too.
//
// A comment too long for export.pdb's page is cut to its first 250
// characters rather than costing the track; the file's own tag is not
// touched.
//
// The playlist is asked of the stick as it is now (playlistWhereabouts,
// which reads each library: not for the GUI thread). An existing one has
// to be in every library the stick has, once, and be a playlist there
// rather than a folder; a new one is made at the
// top level in the libraries that lack it. Otherwise nothing is staged
// and `refusal` says why: tracks listed in a playlist in two libraries
// and not in the third is the disagreement this app is for removing.
// With createWhereMissing it is made in the libraries that lack it, in
// the same save, and is a playlist in the others.
//
// A file the plan found on the stick already (AlreadyOnStick) is not
// imported again, and with a playlist and `onStick` given it is put into
// the playlist like the others, at its place among them: by its row in
// every library, so only when every library has exactly one, and not a second
// time into a playlist every library already lists it in. Otherwise it
// is left out with the reason.
//
// Entries with any other verdict are not this function's: the plan
// already says what happens to them.
//
// `date`: the day of the import, "YYYY-MM-DD". Throws
// std::invalid_argument for a target without libraries, a date that is
// not a day, or a place in the playlist below 0. A file whose place on
// the stick is taken by now is left out.
//
// `found` (#461): the playlists of the playlist files offered, each with
// its `sources`. Each one new is made directly before the first import
// among its members, tied to it; its entries follow everything above, in
// its own order, each tied to the playlist and to its track's import, so
// a cancel keeps whole playlists. A member offered twice goes in as its
// first copy. A track of the stick's goes in where the playlist lacks it,
// and is listed in `addedToPlaylist`, once per entry. Each playlist is
// checked as `playlist` is, of the stick's playlist trees read once
// (`foundTrees`, read here when not given); one that cannot be written
// refuses the whole import. An entry that cannot go in is left out with
// why (entriesLeftOut), the track still imported; a playlist none of
// whose entries can go in is not made (playlistsNotMade).
StagedImport stageTrackImport(const domain::ImportPlan &plan, const ImportTarget &target,
                              application::TrackTagReader &tags, application::TrackMetadataProbe &probe,
                              const std::string &date, const std::optional<ImportPlaylist> &playlist,
                              const OnStickLookup &onStick = {}, const std::vector<ImportPlaylist> &found = {},
                              const PlaylistTreesRead *foundTrees = nullptr);

}  // namespace seabass::gui
