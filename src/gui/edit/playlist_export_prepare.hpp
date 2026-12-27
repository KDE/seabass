// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/track_import_staging.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"

namespace seabass::gui
{

// What the person chose for the questions an export asks (#347). A
// question without an answer here is open, and nothing is staged while
// any is.
struct PlaylistExportChoices
{
    // The other stick has a playlist of that name already.
    enum class Existing {
        Ask,
        // Its missing tracks go to the end of the playlist the other stick
        // has.
        AddMissing,
        // A new playlist, at the top level, named `newName` (a "/" in it
        // is part of the name).
        NewName,
    };
    Existing existing = Existing::Ask;
    std::string newName;
    // A track that cannot be matched with certainty, by its file on the
    // source stick: "" leaves it out, "copy" copies it as a track of its
    // own, and a file of the other stick (one of its candidates) puts that
    // track into the playlist.
    std::map<std::string, std::string> unsure;
    // A track both sticks have whose cues or tempo differ, by its file on
    // the source stick: true puts the other stick's track into the
    // playlist as it is, false leaves it out.
    std::map<std::string, bool> differing;
};

struct PlaylistExportRequest
{
    // The stick the playlist is on (A) and the one it goes to (B), as a
    // page knows them: the PIONEER folder and the Engine Library folder,
    // either may be empty.
    QString sourceRekordboxPath;
    QString sourceEnginePath;
    QString targetRekordboxPath;
    QString targetEnginePath;
    // A's mount point and strong id, for the save to tell it from another
    // stick put in its place.
    PendingChange::SourceStick sourceStick;
    // What the last run for this playlist read
    // (PreparedPlaylistExport::moment): while that stick is as it was, an
    // answer given on the page reads nothing there again.
    std::shared_ptr<const StickSourceMoment> earlier;
    // The playlist on A, by the name Browse lists it under (the one its
    // menu was opened on). Only looked up whole in A's libraries, never
    // cut at a "/": preparing finds the one node of that name and goes on
    // by its titles (PreparedPlaylistExport::playlistTitles).
    std::string playlist;
    // A's library the playlist was picked in ("rekordbox", "onelibrary" or
    // "engine"): its tracks, in its order, are what is exported, and a
    // playlist without tracks there is refused, not taken from another
    // library. Empty: the first library that has tracks in it.
    std::string sourceFormat;
    // The day of the export, "YYYY-MM-DD".
    std::string date;
    PlaylistExportChoices choices;
    // A copied track's cover: from the picture file A's library names
    // (pictureReader), else from the file's tags (coverReader). Unset: no
    // cover.
    std::function<std::optional<CoverPictures>(const std::string &pictureFile)> pictureReader;
    CoverReader coverReader;
    // What reads a copied file's length and tags. Unset: TagLib where the
    // build has it, else nothing (a test sets its own).
    application::TrackMetadataProbe *probe = nullptr;
    application::TrackTagReader *tags = nullptr;
    // What walks B for its audio files. Unset: walkAudioFiles (a test sets
    // its own, to stand in for a folder that could not be read).
    std::function<infrastructure::cleanup::AudioFileWalkResult(const std::string &root,
                                                               const application::CancellationToken &cancel)>
        walk;
    // Called right after A's libraries are read: a test stands in for a
    // restore of A that lands while the export is prepared.
    std::function<void()> afterSourceReadForTesting;
};

// One track of the playlist, in A's order.
struct PlaylistExportRow
{
    enum class Status {
        // Not on B: copied with all that belongs to it.
        Copy,
        // On B already: B's track goes into the playlist.
        OnTarget,
        // Cannot be matched with certainty: a person decides.
        Unsure,
        // On B already with other cues or another tempo: a person decides.
        Differs,
        // Left out, by the person or for the reason given.
        LeftOut,
    };
    std::string sourceFile;
    std::string title;
    std::string artist;
    Status status = Status::LeftOut;
    // Why the status is what it is, in a page's words.
    std::string reason;
    // OnTarget and Differs: B's file. Copy: where the file goes on B.
    std::string targetFile;
    // Unsure: B's tracks it could be, by file, each with its reason.
    std::vector<std::pair<std::string, std::string>> candidates;
    std::uint64_t bytes = 0;
    // What each stick has of the track, for a page to set side by side:
    // its cues (the most any library has) and its tempo, or those of the
    // library they differ in. B's are 0 where no track of B is named.
    int sourceCueCount = 0;
    int targetCueCount = 0;
    double sourceBpm = 0.0;
    double targetBpm = 0.0;
    // Unsure and Differs: the answer given, as PlaylistExportChoices
    // spells it ("", "copy", a file; "keep", "leave"); empty and
    // `answered` false while the question is open.
    std::string choice;
    bool answered = false;
};

struct PreparedPlaylistExport
{
    // Set once the source stick was read.
    std::shared_ptr<const StickSourceMoment> moment;
    // Why nothing can be exported at all, in words for the person. Empty
    // otherwise.
    std::string refusal;
    // What the export goes ahead in spite of, in words for the person:
    // A's libraries holding other tracks in the playlist, part of B that
    // could not be read, Engine cues that stay behind.
    std::vector<std::string> warnings;
    std::vector<PlaylistExportRow> rows;
    int toCopy = 0;
    int onTarget = 0;
    int unsure = 0;
    int differing = 0;
    int leftOut = 0;
    std::uint64_t bytesToCopy = 0;
    std::uint64_t freeBytes = 0;
    // The tracks to copy fit on B, with the room its libraries need.
    bool fits = true;
    // The playlist on A, by its titles from the top level down (a
    // stopgap for #324's playlist path type, as PlaylistInfo::titles).
    std::vector<std::string> playlistTitles;
    // The playlist the tracks go into on B, by its titles: A's, inside
    // the same folders (each one B lacks made by the save), or the new
    // name asked for. targetPlaylist spells them, for the page only.
    std::vector<std::string> targetTitles;
    std::string targetPlaylist;
    // B has a playlist by that name: a question, unless answered.
    bool playlistExists = false;
    // A's playlist cannot go to B under its own titles: B has a playlist
    // where one of its folders would go. A question only a new name
    // answers; nameNeededWhy says why, in words for the page. A title
    // holding a "/" goes to B as it is, and asks nothing.
    // suggestedName is the name offered when a new one is asked for:
    // the playlist's own title, or with an Engine library on B that
    // title as nameWithoutSemicolon() offers it (";" and spaces off the
    // ends, each ";" inside with its spaces made ", ", "" when nothing
    // else is left).
    bool nameNeeded = false;
    std::string nameNeededWhy;
    std::string suggestedName;
    // Why the new name asked for does not answer the question, in words
    // for the page; empty when it does or none is given.
    std::string newNameRefused;
    // Questions still open, in words; staging waits until there are none.
    int openQuestions = 0;
    // The changes of the one save on B, made only when every question is
    // answered and the tracks fit.
    bool staged = false;
    StagedImport staging;
};

// From a playlist on A to the changes of one save on B: both sticks'
// libraries read, the playlist's tracks matched with B's
// (domain::matchTracksAcrossSticks, no audio compared: a track whose
// length alone would settle it stays Unsure), the missing ones planned
// as an import from A (domain::planTrackImport, at A's place on B) and,
// with every question answered, staged (stageTrackImport) with A's
// analysis files, Engine performance data, cues, cover and fields.
//
// Reads both sticks and writes neither: not for the GUI thread. A stick
// with a library that cannot be read takes part in nothing. Throws
// application::OperationCancelled on a cancel.
PreparedPlaylistExport preparePlaylistExport(const PlaylistExportRequest &request,
                                             const application::CancellationToken &cancel);

// The rules preparePlaylistExport decides by, apart for a test.
namespace playlist_export_rules
{

// `file` relative to `root`, with forward slashes; empty when it is not
// under it. `file` may be spelled with the platform's own separators
// (a catalog's path is native): it is folded to generic first, the way
// std::filesystem does on this platform. A root may end in a slash (a
// drive's, "E:/"), as domain::stickPlaceKey takes it. A drive letter
// compares in either case, as Windows has it; nothing else does.
std::string placeUnder(const std::string &file, const std::string &root);

// `place` (relative, forward slashes) under `root`, a root ending in a
// slash or not.
std::string underRoot(const std::string &root, const std::string &place);

// The warning when A's libraries hold other entries in the playlist:
// each library present with the files it has in it in the playlist's
// order (a repeat listed again), and the library the export follows.
// Empty when they all list the same files in the same order; the
// warning says when only the order differs.
std::string libraryDisagreement(const std::vector<std::pair<std::string, std::vector<std::string>>> &filesBy,
                                const std::string &followed);

// The playlist Browse lists as `playlist`, looked for by that whole name
// (never cut at a "/") in each library's nodes, by library.
struct FoundPlaylist
{
    // Why it cannot be told which playlist is meant. Empty otherwise.
    std::string refusal;
    // Its titles, from the first library listing it; empty where none
    // does.
    std::vector<std::string> titles;
    // The libraries whose playlist of that name has those titles.
    std::set<std::string> holding;
    // Each holding library's own id of that playlist: what its tracks'
    // PlaylistMembership::playlistId carries.
    std::map<std::string, std::int64_t> ids;
    // The ones whose playlist of that name has other titles (a "/" inside
    // one of them): another playlist, left out of the export.
    std::vector<std::string> otherTitles;
    // The ones beside `picked` with several playlists of that name that
    // cannot be told apart: not compared with the one exported.
    std::vector<std::string> unclear;
};
// Two nodes of the name in one library cannot be told apart, and are
// refused; a folder of export.pdb or OneLibrary holds no tracks, so it is
// not one of them. An Engine folder (a playlist with children) may hold
// tracks, so it counts. With `picked`, the library the playlist was picked
// in, that one alone decides: its titles are the ones meant, and two of
// the name in another library refuse nothing.
FoundPlaylist findPlaylist(const std::vector<std::pair<std::string, std::vector<PlaylistPathsRead::Node>>> &nodesBy,
                           const std::string &playlist, const std::string &picked = {});

// A library's entries of the playlist, (position, file), in its order:
// by position, and entries of one position by their file (not the order
// the catalog happened to list them in), so two libraries holding the
// same entries read in the same order.
void sortEntries(std::vector<std::pair<int, std::string>> &entries);

// Whether a missing track is copied without the import asking again
// about B's songs alike: when A's libraries knew its length (the
// matching compared titles with it), or the copy was asked for.
bool importAnyway(double knownSeconds, const std::string *unsureChoice);

// A copy planned whose file B has a song alike of (by the file's
// length): the row becomes a question, with B's song as its one
// candidate, answered when `choices` leaves it out or picks that song.
// Returns whether the question is still open.
bool askAboutAlike(PlaylistExportRow &row, const std::string &alikeOnB, const PlaylistExportChoices &choices);

// Whether the main cue of `engineRow` (a track's Engine row) is where
// Engine's analysis put it, nobody having moved it (true), one set or moved
// by hand (false), or cannot be told (nothing).
using EngineMainCueUntouched = std::function<std::optional<bool>(const domain::CatalogRowRef &engineRow)>;

// The cues that go with a track: Engine's, as its row keeps loops too (they
// are read on rekordbox's timeline), else rekordbox's, else OneLibrary's.
// Not Engine's when they were placed at a guessed sample rate (#433), unless
// no other library has any: the track then goes to no Engine library.
// A library whose cues are all junk (domain::isJunkCue(): Engine's main cue
// as its analysis set it, a stray cue in the first second) has none to
// take while another has cues a DJ set (#465).
// Engine's main cue as its analysis set it is none a DJ set, wherever it
// lies, and one set or moved by hand is, even in the first second, where
// `untouched` can tell them apart; where it cannot, by its place as above.
std::vector<domain::CuePoint> cuesToTake(const domain::Track &track, const EngineMainCueUntouched &untouched = {});

// The library those come from ("engine", "rekordbox", "onelibrary"); empty
// when no library has a cue.
std::string cuesTakenFrom(const domain::Track &track, const EngineMainCueUntouched &untouched = {});

// Whether those are another library's because Engine's were placed at a
// guess: a hot cue or loop only Engine has does not go along. A stray cue
// in the first second is none to miss.
bool engineCuesStayBehind(const domain::Track &track, const EngineMainCueUntouched &untouched = {});

// What the overview says of the tracks (`titles`) that is so for.
std::string engineCuesStayBehindWarning(const std::vector<std::string> &titles);

// What the overview says of the tracks to copy (`titles`) whose artist,
// album or key export.pdb could not read (Track::namesUnread, #506): the
// other stick may get them without those.
std::string namesUnreadWarning(const std::vector<std::string> &titles);

// The same of the tracks to copy whose cue points, cover or comment
// export.pdb could not read (Track::cuesDamaged, ::artworkUnread,
// ::commentUnread, #508).
std::string cuesUnreadWarning(const std::vector<std::string> &titles);
std::string artworkUnreadWarning(const std::vector<std::string> &titles);
std::string commentUnreadWarning(const std::vector<std::string> &titles);

// The libraries `formats` names ("rekordbox", "onelibrary", "engine"),
// each as the page names it, joined by ", ".
std::string librariesNamed(const std::vector<std::string> &formats);

// Why a new name cannot be taken when B's playlists could not be read in
// `formats`, the libraries named as librariesNamed() names them.
std::string newNameUnreadable(const std::vector<std::string> &formats);

// The name offered for `title` when B has an Engine library: any ";" or
// space at either end taken off, then each ";" inside, with the spaces
// around it, made ", " ("A ; B" is offered as "A, B"). A "," of the
// title's own stays. A title of ";" and spaces alone offers "", and the
// page's field then waits for a name.
std::string nameWithoutSemicolon(const std::string &title);

// What differs between the same track on both sticks, compared library
// by library where both have a row: the cues (colours aside) and the
// tempo. `text` is empty when nothing does. The counts and tempos are
// those of the library they differ in: the track's own are another
// library's, and can be the same on both sticks. Where only one of the
// two differs, the other is of that same library.
struct Difference
{
    std::string text;
    bool cues = false;
    int cuesOnA = 0;
    int cuesOnB = 0;
    bool tempo = false;
    double bpmOnA = 0.0;
    double bpmOnB = 0.0;
};
Difference differenceOf(const domain::Track &a, const domain::Track &b);

// Turns the row into the question about that difference, with the cue
// counts and tempos that differ side by side.
void askAboutDifference(PlaylistExportRow &row, const Difference &difference);

}  // namespace playlist_export_rules

}  // namespace seabass::gui
