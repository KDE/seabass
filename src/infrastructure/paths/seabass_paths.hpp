// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// Every location Seabass writes to, in one place.
//
// Two roots, and the split is about portability rather than tidiness:
//
//   <stick>/Seabass/   travels with the stick. A DJ can plug it into
//                      another machine and Seabass still finds the
//                      caches, the on-stick backups and the record of
//                      what is waiting to be deleted.
//   ~/Seabass/         stays on this computer. Full stick images (far
//                      too big for the stick they came from), the local
//                      cue backups, and Seabass's own bookkeeping.
//
// These used to be scattered dotfiles at the stick root
// (.seabass-backups, .seabass.log, .seabass-pending-deletions.jsonl,
// .seabass-metadata.jsonl, .seabass-durations.jsonl) plus "~/Seabass
// Backups" and an XDG/LOCALAPPDATA directory. Five hidden files at the
// root of a DJ's stick is not a thing anyone can reason about, and a
// hidden name is exactly wrong here: this is the user's data on the
// user's stick, and they should be able to see it, copy it and delete it
// without knowing to look for dotfiles.
//
// Nothing migrates from the old locations. Seabass is pre-1.0, the
// sticks get written anew, and a migration path is code that would be
// wrong more often than it ran.
namespace seabass::infrastructure::paths
{

namespace fs = std::filesystem;

// ---- making folders on a stick (#308) -------------------------------
// Whether `root` is a stick's root as it is now: a folder that holds a library ("PIONEER" or
// "Engine Library"), or is a mount of its own (another device than the folder it is in; on Windows a drive
// root). A mount point that stays after the stick went (an fstab line, a stale empty folder) is neither.
// The one rule for every writer that makes folders on a stick.
bool isStickRoot(const fs::path &root, std::error_code &ec) noexcept;

// Test seam: roots this accepts count as sticks, when they are folders, whatever they hold. A test whose
// fake sticks are bare folders in its scratch area installs one (testing::everyScratchFolderIsAStick()).
void setStickRootRuleForTesting(std::function<bool(const fs::path &root)> accepts);

// Which folder a path was when it was looked at: the device and the node on it (Windows: the volume serial and
// the file index). Equal again later: it is still that very folder, not another one at the same place (a mount
// point that stays after the stick went is another folder than the stick's root was).
struct FolderIdentity
{
    std::uint64_t device = 0;
    std::uint64_t node = 0;
    bool known = false;  // false: the folder could not be looked at
    bool operator==(const FolderIdentity &) const = default;
};
FolderIdentity folderIdentityOf(const fs::path &folder) noexcept;

// Makes `folder` and the folders above it, as create_directories() does, for a folder on the stick whose root
// is `stickRoot`, and only while that is a stick root (isStickRoot()): a stick that was pulled has no root any
// more, and making it again would put folders, and the files that follow, on the computer's own disk, at the
// mount point, where the next mount of the stick is meant to find nothing. Refused with no_such_device then.
// An empty `stickRoot` says the folder is not on a stick, and it is made as ever (a local folder). Returns
// true when `folder` is there afterwards.
//
// `sameFolder`: for a root the user named (a CLI argument, a folder chosen as a library), which need not look
// like a stick (no PIONEER or "Engine Library" in it): the rule is then that the root is still that folder,
// as it was looked at (folderIdentityOf), not that it looks like a stick.
bool makeFolderOnStick(const fs::path &folder, const fs::path &stickRoot, std::error_code &ec,
                       const FolderIdentity *sameFolder = nullptr) noexcept;

// ---- on the stick -------------------------------------------------
// A catalog path is the "PIONEER" or "Engine Library" folder; the stick
// root is its parent.
std::string stickRootForCatalogPath(const std::string &catalogPath);

// A stick root in the one spelling a track's path on the stick is built
// from: lexically normal and without a trailing separator, so
// "/media//x/./STICK/", "D://" and "D:/." give what "/media/x/STICK" and
// "D:\" give. A bare root ("/", "D:\") keeps its separator, which is
// the root itself. Native separators.
//
// For a root that is joined with a stored path or compared by prefix
// against a Track::filePath; stickRootForCatalogPath() keeps whatever
// spelling its caller handed it, and its callers compare it with each
// other, not with track paths.
std::string normalStickRoot(const std::string &stickRoot);

// The stick root of a "PIONEER" or "Engine Library" folder, in
// normalStickRoot()'s spelling. The folder is normalized first:
// parent_path() of "D:/PIONEER/" is the PIONEER folder itself, and of
// "STICK/./PIONEER" is "STICK/.".
std::string normalStickRootForCatalogPath(const std::string &catalogPath);

// `file` below the stick root `stickRoot` as export.pdb and OneLibrary
// store a path: "/" and `file`'s own names below the root joined by "/"
// ("/Contents/Artist/a.mp3"). nullopt when `file` is not below the root,
// is the root itself, or a path cannot be read. Never throws.
//
// From the two strings alone, never the filesystem (#180): asking it,
// as std::filesystem::relative() does through weakly_canonical(), gives
// the disk's letter case on Windows (MSVC) and macOS and a link's target
// wherever links are followed, so a lookup by that spelling found the
// row in the disk's spelling where the caller asked for the row in its
// own, and found it on one platform and not on another. The names below
// the root keep the caller's letters; the root's names are compared by
// application::normalizedPathKey and cut off by count, so "d:\", "D:/"
// or a root folder in another letter case is the same root. Both paths
// are taken lexically normal ("." and ".." resolved as names, a trailing
// separator dropped), and on Windows without the "\\?\" prefix
// longPathSafe() puts on a long path. A root given through a link and a
// file given through its target (or the other way round) are two
// places here, as they are to the key lookups.
std::optional<std::string> spellingBelowStickRoot(const std::string &stickRoot, const std::string &file);

// The names folders on the stick list, kept for sameFileOnStick(), by a
// lookup that asks it of many rows (#152). Kept as long as its owner is;
// sameFileOnStick() trusts a kept listing only where a name made or
// removed since cannot change its answer. A kept listing is read again
// when `again` and the folder may have changed since it was taken
// (#172): a file made, moved in or taken out there moves the folder's
// modification time on the filesystems that keep it, and only that can
// change what the folder lists -- but a change within the same timestamp
// tick as the listing leaves the time equal, so, as git does with an
// index entry, the kept listing is trusted only where the folder's time
// is older than the wall-clock time the listing was taken at by a margin
// of two seconds; otherwise the folder is listed again.
class FolderNames
{
public:
    // The names `folder` lists, as the filesystem spells them, read again
    // when `again` and the kept listing cannot be trusted (its folder's
    // modification time has moved since it was taken, or is not clearly
    // older than the listing's own wall-clock time), and kept in place of
    // what was kept; nullopt when it cannot be read, or any name in it
    // cannot be: a listing is whole or none. Never throws.
    const std::optional<std::set<std::string>> &of(const fs::path &folder, bool again = false);

    // Of the names of() last gave for `folder`, those whose
    // application::normalizedPathKey is `key`; none where it gave nothing.
    // Every name is keyed once per listing, on the first question.
    const std::vector<std::string> &ofKey(const fs::path &folder, const std::string &key);

private:
    struct Listing
    {
        std::optional<std::set<std::string>> names;
        // The wall-clock time at which `names` was read. A kept listing is
        // trusted only where the folder's modification time now is older
        // than this by the margin above; a change in the same tick as the
        // read leaves the folder's time within it.
        std::chrono::system_clock::time_point listedAt;
        std::optional<std::unordered_map<std::string, std::vector<std::string>>> byKey;  // `names`, once asked for
    };
    std::map<std::string, Listing> m_names;
};

// Whether two spellings of a path on the stick open one file (#152), for
// two spellings that share an application::normalizedPathKey: false when
// both are there and a folder on the way lists the two spellings of one
// of its names as two entries (a case-sensitive stick holding "A.mp3"
// beside "a.mp3"), true when both are there and each folder lists only
// one of the two spellings where they differ (FAT32 and exFAT, which fold
// case, and macOS, which lists names decomposed). nullopt when either is
// not there, either has no root (the check is root_path(), which
// "\\Contents\\x.mp3" on Windows passes while not absolute), a folder
// cannot be read, it lists neither spelling, or anything else cannot be
// answered. Decided by what the folders list, never by device and inode,
// which a FUSE mount may make up per name. A link counts as a name of its
// own: a symlink or a hard link beside its target in the other spelling
// answers "two files", and the row in that spelling is left out (the safe
// way round; FAT32 and exFAT hold no links). Where a folder lists neither
// spelling while both open (a folder "ARTIST" asked as "Artist" and
// "artist" on a disk folding case), both are the one entry it lists
// under that key; with no such entry, or two, there is no answer. Nor is
// there one where the two differ in how an accent is stored and this
// computer opens two such files as one (a Mac, troubleWithNames()).
//
// `folders` keeps the listings; whether each path is there is asked every
// time. A kept listing is trusted where it lists both spellings: two
// entries listed at once were two files, and a name removed since fails
// its own check first. Where it lists one, the folder is read again
// unless the folder's modification time is clearly older than the
// listing's own wall-clock time, so a file made since in the other
// spelling (an import's copy, a file moved back), in the same timestamp
// tick as the listing as well, is seen; where the time stands still from
// before the listing, the kept listing answers. A backslash is a separator
// in both paths, on every system. Never throws.
std::optional<bool> sameFileOnStick(const std::string &a, const std::string &b, FolderNames &folders);

// Whether a catalog row naming `rowFile` is a row of the file `file`, for
// two paths that share an application::normalizedPathKey (#473):
// false where sameFileOnStick() says so. Otherwise, whether both are there
// or not, by what the folders hold under that key: at most one file is that
// one, whichever way it is spelled, since there is no other the row could
// mean (FAT32 on Linux says "é.mp3" is not there beside "É.mp3", and will
// not make it either; and a file that is missing keeps its row). False where
// a folder on the way lists both spellings, two places. nullopt with two or
// more files under the key (exFAT opens a third spelling as one of the two,
// without saying which), or where a path or a folder cannot be looked
// at. A backslash is a separator in both. Paths spelled alike are answered
// without a look. Never throws.
std::optional<bool> isRowOfFile(const std::string &rowFile, const std::string &file, FolderNames &folders);

// The files on the stick whose path is `file`'s but for how an accented
// letter is written (#501), in one of two ways. Its accent is stored
// otherwise: "Café.mp3" beside the same name with the "é" as an "e" and an
// accent. FAT32 and exFAT keep the two apart except on a Mac, which lists the
// second form where the first is stored, so a path that came from a Mac may
// name no file elsewhere while its file is there. Or it is a capital: Linux
// may open "cafe.mp3" as "CAFE.mp3" on such a stick, and not "café.mp3" as
// "CAFÉ.mp3". So any other path of the same application::normalizedPathKey,
// where the key holds a letter outside ASCII. Only what the folders
// below `stickRoot` list, folders on the way included; `file` itself is never
// one of them. It may be another file all the same (#473): a caller that
// writes or removes has to know more than this. Never throws.
struct OtherAccentForms
{
    std::vector<std::string> files;
    // A folder or a file could not be looked at: there may be more.
    bool cannotTell = false;
};
OtherAccentForms otherAccentForms(const std::string &file, const std::string &stickRoot, FolderNames &folders);

// Whether `file` is gone from the stick, for a caller that drops something
// once it is: the one answer for all of them.
struct IsItGone
{
    enum class Answer
    {
        There,
        Gone,
        // Not there under this name, and another file's name differs only in
        // how an accented letter is written (otherAccentForms()): `other`.
        OtherName,
        // `why`: the filesystem, a folder on the way, a name this computer
        // lists and cannot open (doubtAboutName()), or the stick is out.
        CannotTell
    };
    Answer answer = Answer::CannotTell;
    std::string other;
    std::string why;
};
IsItGone isItGone(const std::string &file, const std::string &stickRoot, FolderNames &folders);

// `file` as the stick stores its name, where that differs from `file` in the
// form of an accent although `file` opens it: a Mac on FAT32 or exFAT (#501),
// nothing anywhere else. At most one. cannotTell when two entries are listed
// alike, or a look failed. Never throws.
OtherAccentForms storedAccentForm(const std::string &file, const std::string &stickRoot, FolderNames &folders);

// Whether `file` opens the very file `stored` is, as such a Mac has it: one
// file on the volume, in two forms of an accent. False when it can't be told.
bool opensByOtherAccentForm(const std::string &file, const std::string &stored, const std::string &stickRoot);

// Where one of two files of almost the same name can be renamed or removed,
// as the end of such a sentence: a Mac cannot tell the two apart itself.
#ifdef __APPLE__
inline constexpr const char *RenameTwinWhere = "on a Windows or Linux computer";
#else
inline constexpr const char *RenameTwinWhere = "on your computer";
#endif

// Which of `rows`, rows of ONE library that isRowOfFile() takes for the
// file `file`'s, may be another file's all the same (#479): two paths that
// write an accent in another way (domain::accentsWrittenOtherwise()) and
// that the stick does not say are one. A program lists a file once, so they
// are two tracks, of which one has lost its file. `file` counts as one of
// the paths only when the library has it: `listed`. One answer per row.
std::vector<bool> mayBeAnotherTracks(const std::vector<std::string> &rows, const std::string &file, bool listed,
                                     FolderNames &folders);

// What a change hands the lookups of a file's rows (#473, #479): a row in
// another spelling is then taken only while isRowOfFile() says it is the
// file's, and one it cannot tell is left out and sets `unsure`, also beside
// rows that are the file's. Unsure with no row found is not "not listed".
// A delete lists its folders for itself alone: on FAT32 and exFAT a
// folder's time does not show that a file came in since, and it cannot be
// taken back. An edit, which can, keeps one for the save (askWhoseRow()).
struct AskWhoseRow
{
    FolderNames folders;
    bool unsure = false;
    // The paths found so far, in any library, to be one of two tracks of
    // which one has lost its file (mayBeAnotherTracks()), "/" between
    // their parts.
    std::set<std::string> ofTwoTracks;
    // A library of the stick was not read, so it may list two such tracks
    // that nothing here knows of. A row whose accents are written otherwise
    // than the file's is then not told either, unless both open one file.
    bool libraryNotRead = false;
};

// The same, with what other libraries showed (`ask.ofTwoTracks`), which it
// adds to: one library listing both tracks tells what a row that is
// another's only one of the two is (#479).
std::vector<bool> mayBeAnotherTracks(const std::vector<std::string> &rows, const std::string &file, bool listed,
                                     AskWhoseRow &ask);
// Adds the two tracks of each such pair among `paths`, all the files ONE
// library lists, to `ask.ofTwoTracks`.
void learnTwoTracks(const std::vector<std::string> &paths, AskWhoseRow &ask);

// For tests: `rule` may change every listing FolderNames reads, as a
// filesystem folding case lists one name where the test's disk has
// several. An empty rule takes it away.
void setFolderListingRuleForTesting(std::function<void(const fs::path &folder, std::set<std::string> &names)> rule);

// Whether two paths are spelled alike once their separators are one
// form ("/" and "\" on Windows). False when either cannot be read.
bool spelledAlike(const std::string &a, const std::string &b);

// <stick>/Seabass
fs::path stickDir(const fs::path &stickRoot);
// <stick>/Seabass/backups -- one directory per backup, each holding a
// deflated backup.zip. Undo copies taken before a save writes.
fs::path stickBackupsDir(const fs::path &stickRoot);
// <stick>/Seabass/caches -- derived data that can always be rebuilt by
// re-reading the stick, so it is safe to delete and never restored.
fs::path stickCachesDir(const fs::path &stickRoot);
// <stick>/Seabass/orphaned -- files staged for deletion but not yet
// deleted, and the record of what they were.
fs::path stickOrphanedDir(const fs::path &stickRoot);

fs::path stickOperationLog(const fs::path &stickRoot);
fs::path stickPendingDeletions(const fs::path &stickRoot);
fs::path stickMetadataCache(const fs::path &stickRoot);
// <stick>/Seabass/rekordbox-baseline.tsv.gz -- how the rekordbox side
// looked when Seabass last knew it level with Engine (Sync after
// Rekordbox Export's three-way merge). Deliberately NOT in the caches
// directory: it cannot be rebuilt from the stick, and it is a backup
// target of the save, so Undo rolls it back with the catalogs.
fs::path stickRekordboxBaseline(const fs::path &stickRoot);
// <stick>/Seabass/rekordbox-baseline-more.tsv.gz -- the record's companion
// (#368): facts the record's format version 1 has no room for, beside it
// and bound to it by its #sha256 line (rekordbox_baseline_more_file.hpp).
// Everything that treats the record specially treats this file the same.
fs::path stickRekordboxBaselineMore(const fs::path &stickRoot);
// <stick>/Seabass/backup-of.tsv.gz, on a backup stick: which stick it is a
// backup of, and what both had in common after the last update (#348,
// backup_stick_note_file.hpp). Cannot be rebuilt either.
fs::path stickBackupNote(const fs::path &stickRoot);
// <stick>/Seabass/beat-grids.tsv -- per track, the beat grid Copy Beat
// Grids last wrote to Engine, so a later copy can tell its own grid from
// one the DJ set on the player. Not in the caches directory either: it
// cannot be rebuilt from the stick.
fs::path stickBeatGridLedger(const fs::path &stickRoot);
// <stick>/Seabass/playlist-tracks-children.tsv: which "<name> tracks"
// playlist on the Pioneer side holds the own tracks of an Engine playlist
// that also holds playlists (#361, local/playlist_tracks_children_file.hpp).
// Not in the caches directory: it cannot be rebuilt from the stick, and
// it is a backup target of the save.
fs::path stickPlaylistTracksChildren(const fs::path &stickRoot);
// <stick>/Seabass/analysis.tsv.gz: per track, what Seabass's own
// analyser wrote for it and with which revision of the analyser, so a
// later Seabass can tell an analysis it could improve from a grid changed
// since by hand or on a player (local/analysis_ledger_file.hpp). Not in
// the caches directory: it cannot be rebuilt from the stick.
fs::path stickAnalysisLedger(const fs::path &stickRoot);
// <stick>/Seabass/engine-analysis -- per track, the player's own analysis
// of an Engine row as it was before Seabass first replaced any of it
// (local/kept_engine_analysis_file.hpp), so Beat Grids & Waveforms can put
// it back. One file per track. Beside the ledger, and for its reason: it
// cannot be rebuilt from the stick.
fs::path stickKeptEngineAnalysisDir(const fs::path &stickRoot);
// <stick>/Seabass/rekordbox-analysis -- per track, rekordbox's analysis
// files (.DAT, .EXT, .2EX) and the tempo and key of its rows as they were
// before Analyse again first replaced them
// (local/kept_rekordbox_analysis_file.hpp), so Restore original analysis
// can put them back. One file per track, beside the Engine ones.
fs::path stickKeptRekordboxAnalysisDir(const fs::path &stickRoot);
// <stick>/Seabass/engine-folders -- one file per Engine library (its
// Information.uuid), the playlists Seabass made as folders there: a
// format header, then one "<libraryUuid>:<playlistId>:<parentListId>:<title>"
// line per folder (local/engine_folder_marks.hpp). Engine
// keeps no folder flag, so an empty folder Seabass made reads back as an
// empty playlist; this is Seabass's own side store, never the Engine
// database (#360).
fs::path stickEngineFolderMarksDir(const fs::path &stickRoot);
// <stick>/Seabass/engine-my-tags.tsv -- which Engine playlists are
// rekordbox's My Tags (#369, local/engine_tag_marks.hpp).
fs::path stickEngineMyTags(const fs::path &stickRoot);
// Where the DJ first put every cue Seabass moved (#192,
// local/cue_origins_file.hpp): one small file per audio file.
fs::path stickCueOriginsDir(const fs::path &stickRoot);
// Whether `file` is in such a folder, on whatever stick.
bool isInCueOriginsDir(const fs::path &file);
fs::path stickDurationCache(const fs::path &stickRoot);
// Where the music starts and stops inside each file, once measured.
// Separate from the duration cache because it costs a full decode to
// fill and only a few files per scan ever need it.
fs::path stickSilenceCache(const fs::path &stickRoot);
// How far apart pairs of copies of one song are, once measured (local/
// alignment_cache.hpp). A full decode of both files to fill.
fs::path stickAlignmentCache(const fs::path &stickRoot);
// Each file's mix measures (kick lag, groove), once listened to
// (local/mix_cache.hpp). A full decode of the file to fill.
fs::path stickMixCache(const fs::path &stickRoot);

// ---- on this computer ---------------------------------------------
// Where everything Seabass keeps on this computer lives.
//
// Resolved in order: an explicit override set by the application from
// the user's preference, then $SEABASS_HOME (which is what the test
// suite uses, so a test run can never write into the real tree), then
// <home>/Seabass.
fs::path localRoot();

// Sets the override above, or clears it when given an empty path. Called
// once at startup from the stored preference; never from library code,
// which has no business deciding where the user keeps their data.
void setLocalRootOverride(const fs::path &root);
// ~/Seabass/backups/full -- whole-stick images. The user-facing default
// for Backup USB Stick; changeable in settings.
fs::path localFullBackupsDir();
// ~/Seabass/backups. The backup of a save is not here but on its stick.
fs::path localBackupsDir();
// ~/Seabass/metadata -- Seabass's own bookkeeping: the local cue store,
// edit-lock cookies, benchmark history. Not user-facing, but kept here
// rather than under XDG/LOCALAPPDATA so everything Seabass owns is in
// one place the user can find, back up and delete.
fs::path localMetadataDir();

// ~/Seabass/metadata/browsed-backups -- the extracted catalogs of a stick
// backup being browsed, one directory per archive. Derived data with an
// obvious source: safe to delete at any time, and re-created by opening
// the backup again. Under metadata rather than backups/ because it is
// bookkeeping, not something the user put there.
fs::path localBrowsedBackupsDir();

// ~/Seabass/metadata/engine-artwork -- covers an Engine library keeps
// inside its database, written out as files so they can be shown, one
// directory per library (its Information uuid). Derived data, safe to
// delete at any time, and never written to the stick.
fs::path localEngineArtworkDir();

// ~/Seabass/metadata/extracts -- audio files extracted from a browsed
// stick backup's archive, to play them or decode a waveform from them
// (#226). Beside browsed-backups, and outside every cache root a re-open
// replaces: an extract is a few megabytes, not something to lose quietly,
// and /tmp would put it on a RAM-backed filesystem where it costs its
// size again in memory. Names carry the owning process's pid and start
// id, so a run that crashed leaves files removeStaleBrowsedBackupExtracts()
// can tell from a live one's.
fs::path localExtractsDir();

}  // namespace seabass::infrastructure::paths
