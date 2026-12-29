// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "domain/recorded_my_tags.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"

// The My Tags lines of the record's companion (#369,
// rekordbox_baseline_more_file.hpp):
//
//   m f (no pathKey) stickRelativePath count category name category name...
//        -- the tags of the file at that exact path, as rekordbox and Engine
//           both had them after the last Sync that finished; count 0: none.
//           A file without a line is not recorded, never "no tags".
//   v f (no pathKey) c categoryId category
//   v f (no pathKey) t categoryId category name exportExtId oneLibraryId
//        -- rekordbox's categories and tags then, in its order, those no
//           track has among them. An id is empty where that file had none.
//   w f (no pathKey) count id category name id category name...
//        -- a save is changing the tags in Engine. Written before the first
//           change and taken away with the new m lines, so it is still there
//           after a save that was cut off or could not record them. With the
//           names Engine's playlists of the tags have in the lines above, by
//           their ids there, a folder's without a name: that save may have
//           given them others. Without any of it, not said.
//
// FREE, where the genre's line is bound: a bound line stops counting as soon
// as anyone else writes the record, and the next writer drops it. Seabass 1.0
// writes the record with every save of a rekordbox library and knows no tags,
// so a stick used with it once would lose them without a word, and a tag taken
// off in rekordbox would stay in Engine for good. Nothing but a Sync of this
// Seabass changes tags, so what both sides agreed on stays true whatever the
// record beside it says. What the binding is for, telling a save that was cut
// off, is w's here. An older Seabass keeps lines of kinds it does not know.
//
// A file's line goes with the file: when Seabass deletes it
// (noteTracksDeleted()), and with every record that does not list it
// (rewriteRecordedGenres()). Else a file imported again at the path would
// have the tags of the one before it. Seabass 1.0 does neither: a file deleted
// and imported again there, with no save of this Seabass in between, still has
// its old line. A reader takes only the lines of tracks the record lists.
namespace seabass::infrastructure::local
{

inline constexpr std::string_view MyTagsKind = "m";
inline constexpr std::string_view MyTagVocabularyKind = "v";
inline constexpr std::string_view MyTagsBeingWrittenKind = "w";

// What the lines say. Not believed, and so not recorded: an m line without a
// path, whose count is not a number or not that of its tags, and two lines of
// one path. A v line that says too little is left out.
domain::RecordedMyTags recordedMyTags(const BaselineMoreReading &reading);
domain::RecordedMyTags recordedMyTags(const std::filesystem::path &stickRoot);

// The tags as a save left them on the stick, never as it meant to write them.
struct TagsAfterCommit
{
    // Every file whose tags rekordbox and Engine agree on, by its exact path
    // as the record spells it, whether or not the save touched it.
    std::map<std::string, std::set<domain::MyTagName>> agreed;
    // Files nothing is carried for: what was recorded may no longer hold.
    std::set<std::string> forgotten;
    // Of the paths above and the record's: the spellings of files the stick
    // tells apart though they share a pathKey (#474), as
    // GenresAfterCommit::apartPaths. Each goes by its exact path alone; any
    // other file agreed on or forgotten under another spelling is forgotten.
    std::set<std::string> apartPaths;
    // A save before this one was cut off while it changed tags: what the plan
    // read (domain::RecordedMyTags::interrupted), not what is there now, which
    // is this save's own w. Then nothing is carried: w goes with this record,
    // and a line nobody agreed on would be believed from the next Sync on.
    bool afterInterrupted = false;
    // And some of what it left different is not decided yet: w stays, and the
    // next Sync asks again.
    bool stillOpen = false;
    // For that w: domain::RecordedMyTags::playlists.
    std::map<std::int64_t, domain::MyTagName> playlists;
    // rekordbox's now; nullopt where it could not all be read, and the one
    // recorded before is kept.
    std::optional<std::vector<domain::RecordedMyTag>> vocabulary;
};

// The m lines beside a record of `recordTracks` (pathKey, exact path): what
// is agreed, else what was recorded unless it is forgotten. A track the record
// does not list gets none.
//
// `before` has no line of a track that is new to the record: each record
// before took them away (tagLinesOf()).
std::map<GenreTrack, std::set<domain::MyTagName>> tagsToRecord(const std::vector<GenreTrack> &recordTracks,
                                                               const domain::RecordedMyTags &before,
                                                               const TagsAfterCommit &after);

// The m lines of the files `keep` says yes to, by their exact path, for a
// write that is not about tags; nullopt when that is all of them.
std::optional<BaselineMoreKind> tagLinesOf(const BaselineMoreReading &reading,
                                           const std::function<bool(const std::string &)> &keep);

// The m, v and w kinds as rewriteRecordedGenres() writes them, in one write
// with the genres: the new m lines, the vocabulary, and w gone unless
// TagsAfterCommit::stillOpen.
std::vector<BaselineMoreKind> tagKinds(const std::vector<GenreTrack> &recordTracks, const BaselineMoreReading &before,
                                       const TagsAfterCommit &after);

// Notes that a save is about to change the tags in Engine (w). Called before
// the first change; false, with `error`, when it could not be noted, and then
// nothing may be changed. `playlists`: the names of Engine's playlists of the
// tags now, by their ids. Where the note is there already its own names stay,
// less those of playlists Engine no longer has: an id may be another's in a
// new library. Then nothing is written unless one goes.
// `beforeWrite` and `note` as in writeRekordboxBaselineMoreKinds().
bool noteTagsBeingWritten(const std::filesystem::path &stickRoot,
                          const std::map<std::int64_t, domain::MyTagName> &playlists,
                          const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                          BaselineMoreWriteNote *note = nullptr);

}  // namespace seabass::infrastructure::local
