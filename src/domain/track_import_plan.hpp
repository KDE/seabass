// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

// Importing audio files from the computer onto a stick as new tracks:
// what happens to each file offered, decided before a byte is copied.
// Pure: the files' facts, the stick's files and the stick's library rows
// come in, the filesystem is asked only through ImportPlanTools.

// What the plan does with one offered file.
enum class ImportVerdict {
    // Copied to `destination` and given a row in the stick's libraries; or,
    // offered from this very stick (`inPlace`), given the rows where it is.
    Import,
    // These bytes are on the stick already (`existingPath`): the very file
    // offered, or a copy of it under any name. Nothing is copied.
    // `inLibrary` says whether a library lists that file. One that no
    // library lists is an Import when it is itself what was offered. It
    // stays as it is when a copy of it was offered from elsewhere, when
    // the stick's listing does not have it, and when it is where no music
    // is taken from (isNoPlaceForMusic()).
    AlreadyOnStick,
    // The library holds another file with this artist and title (or, with
    // no tags, this file name) and the same length: `existingPath`. It
    // may be the same recording as another encode or another mix that
    // runs as long. A person decides; ImportChoices::importAnyway makes
    // it an Import.
    PossibleDuplicate,
    // The same file is imported, or found on the stick, earlier in the
    // list (`existingPath` is that earlier source), which carries it.
    OfferedTwice,
    // Not an extension the stick's libraries take.
    UnsupportedFormat,
    // No tags reader could find a playing length in it, or its size is
    // not known: a file this code cannot understand does not become a
    // track.
    Unreadable,
    // Larger than one file may be on the stick's filesystem.
    TooLargeForFilesystem,
    // The stick has no room left for it after the files before it.
    DoesNotFit,
};

// One file offered, as the computer has it.
struct ImportFile
{
    // filePath is the source, absolute; filename, fileSizeBytes, and what
    // the tags gave: title, artist, album, durationSeconds. The shape
    // application::unreferencedFilesAsTracks gives a file (format "disk").
    Track file;
    // False when the tags reader could not read the file at all.
    bool readable = false;
};

// One audio file on the stick, catalogued or not.
struct StickAudioFile
{
    std::string path;  // absolute, as the library rows spell their filePath
    std::uint64_t sizeBytes = 0;
};

// What the save writes for each imported track besides its audio file,
// as the plan counts it: the small files of the track's own (rekordbox's
// three analysis files, the cover pictures, Engine's overview), the
// folders made for them, and what the library files grow by. Sizes are
// estimates from above, a part for every track and a part for every
// second of it. See importSideWrites().
struct ImportSideWrites
{
    struct Size
    {
        std::uint64_t fixedBytes = 0;
        std::uint64_t bytesPerSecond = 0;
    };
    // Each a file of its own: it takes whole clusters, at least one.
    std::vector<Size> files;
    // Folders made for one track alone (its analysis folder and the
    // folder above it).
    std::uint64_t foldersPerTrack = 0;
    // Folders a run of tracks shares (rekordbox's artwork folders hold
    // twenty pictures each): this many more for the first imported track
    // and for every `tracksPerSharedFolder`-th after it.
    std::uint64_t sharedFolders = 0;
    std::uint64_t tracksPerSharedFolder = 0;
    // What the library files grow by. Their copies (a backup, the new
    // file beside the old while it is put in place) are the stick's
    // reserve (ImportStick::reserveBytes), which counts them as they are.
    Size libraryGrowth;
};

// Where the stick's allocation unit is not known, each small file and
// each folder of ImportSideWrites counts this much: the largest cluster
// exFAT gives a stick of up to 256 GB.
inline constexpr std::uint64_t UnknownClusterBytes = 128 * 1024;

// What the save writes beside each imported track on a stick with these
// libraries ("rekordbox", "onelibrary", "engine"): with `analysed`, the
// analysis Seabass made of each file; with `covers`, the cover pictures,
// counted for every track because the plan does not know which files
// have one.
ImportSideWrites importSideWrites(const std::set<std::string> &formats, bool analysed, bool covers);

struct ImportStick
{
    std::string root;  // the stick's mount point, absolute
    // Every row of every library on the stick.
    std::vector<Track> libraryTracks;
    // Every audio file on the stick.
    std::vector<StickAudioFile> files;
    std::uint64_t freeBytes = 0;
    // Kept free whatever is imported: the libraries and their undo copies
    // are written after the audio.
    std::uint64_t reserveBytes = 0;
    // The filesystem's allocation unit: a file takes whole ones, and a
    // new folder one. 0 when not known, which counts bytes as they are.
    std::uint64_t clusterBytes = 0;
    // The largest file the filesystem holds; 0 for no limit worth
    // checking. See maxFileBytesFor().
    std::uint64_t maxFileBytes = 0;
    // Written beside each imported file, counted in its room.
    ImportSideWrites sideWrites;
    // Lowercase, with the dot. See importableExtensions().
    std::set<std::string> acceptedExtensions;
};

// Both required: planTrackImport throws std::invalid_argument without
// them, and for a stick whose root is empty or the filesystem's own root.
struct ImportPlanTools
{
    // application::normalizedPathKey.
    std::function<std::string(const std::string &)> pathKey;
    // Whether two files hold the same bytes. Asked only for two files of
    // one size. False when it cannot tell.
    std::function<bool(const std::string &, const std::string &)> sameBytes;
    // application::composedPathSpelling: how a name Seabass chooses for a
    // copy is spelled. A Mac stores every name on FAT32 and exFAT composed
    // whatever it is asked for, so any other spelling in a library names no
    // file there (#494).
    std::function<std::string(const std::string &)> composed;
};

struct ImportChoices
{
    // Source paths of PossibleDuplicate files to import all the same.
    std::set<std::string> importAnyway;
};

struct ImportPlanEntry
{
    ImportFile offered;
    ImportVerdict verdict = ImportVerdict::Unreadable;
    // Import: where the file goes, relative to the stick's root, with
    // forward slashes. See importDestination(). With `inPlace`, where it
    // is, as the stick's listing spells it.
    std::string destination;
    // Import: the file is on this stick already, at `destination`.
    // Nothing is copied, and nothing may ever remove or replace it.
    bool inPlace = false;
    // AlreadyOnStick and PossibleDuplicate: the file on the stick,
    // absolute. OfferedTwice: the earlier source.
    std::string existingPath;
    // AlreadyOnStick: a library has a row for existingPath.
    bool inLibrary = false;
    // DoesNotFit: what the file would have taken, the number the verdict
    // compared with the room left (whole clusters, new folders, what is
    // written beside it). 0 for every other verdict.
    std::uint64_t costBytes = 0;
};

struct ImportPlan
{
    // One per offered file, in the order offered.
    std::vector<ImportPlanEntry> entries;
    // The Import entries together, less those taken in place.
    std::uint64_t bytesToCopy = 0;
    // The room for tracks before and after the Import entries: the
    // stick's free bytes less its reserve, then less what each Import
    // entry costs.
    std::uint64_t roomBytes = 0;
    std::uint64_t roomLeftBytes = 0;

    size_t count(ImportVerdict verdict) const;
};

// Whether a file, by its path from the stick's root, is one the person
// does not see there: a name on the way, or its own, that starts with a
// dot (.Trashes, .Trash-1000, macOS's "._name.mp3"), or one of Windows'
// own folders ($RECYCLE.BIN, System Volume Information). Music in a bin was
// thrown away: a folder offered with a bin in it does not bring it back.
// Nor is a file in Seabass's own folder (undo copies, tracks removed and not
// deleted yet) or in rekordbox's PIONEER, both at the root. Engine
// Library/Music is one: Engine DJ keeps tracks there.
bool isNoPlaceForMusic(std::string_view relativePath);

// Decides every offered file, in the order offered. The song match is
// domain::matchTracks across libraries: artist and title, or the file
// name for a file without tags, and lengths within
// MatchingPolicy::exactMatchSeconds().
ImportPlan planTrackImport(const std::vector<ImportFile> &offered, const ImportStick &stick,
                           const ImportPlanTools &tools, const ImportChoices &choices);

// One path segment every filesystem a stick is formatted as accepts, and
// Windows can open again: the characters FAT32 and exFAT refuse
// (\ / : * ? " < > |) become '_', control characters and bytes that are
// not UTF-8 go, and so do dots and spaces at the start and at the
// end (Windows strips those and then cannot find the file). A name
// Windows reserves (CON, NUL, COM1 ...) gets a '_' in front. Cut to
// `maxUtf16Units` on a character boundary; `fallback` when nothing is
// left.
//
// This renames, it does not transliterate: the library row keeps the
// artist and title as the tags spell them, only the folder and file name
// on the stick differ, and the plan shows them.
std::string stickSafePathSegment(std::string_view text, std::string_view fallback, size_t maxUtf16Units = 120);

// The same for a file name, cutting the stem and keeping the extension.
std::string stickSafeFileName(std::string_view fileName, size_t maxUtf16Units = 120);

// Where an imported file goes, relative to the stick's root:
// "Contents/<artist>/<album>/<file name>", the layout rekordbox exports
// in, with its "UnknownArtist" for a file whose tags name no artist. A
// file whose tags name no album goes under the name of the folder it is
// in on the computer ("UnknownAlbum" when there is none). The file keeps
// its own name. Not yet made unique: the plan adds " (2)" before the
// extension when another file has the place, and puts it one folder
// deeper in a full folder (ImportFolderSplitAbove).
std::string importDestination(const Track &file);

// A folder of the stick holding more files than this, with those the
// import brings, takes the new ones into a folder for each first letter
// of their names (importLetterFolder()): long folders are slow to browse
// on a player. The files already there stay where they are.
inline constexpr size_t ImportFolderSplitAbove = 500;

// The letter folder of a file name: "A" to "Z" for a name starting with
// a letter of a to z in either case, "0-9" for a digit, "#" for anything
// else.
std::string importLetterFolder(std::string_view fileName);

// The extensions (lowercase, with the dot) a stick with these libraries
// takes: what every one of them can list, since a track belongs in all of
// a stick's libraries. `formats` are Track::format values ("rekordbox",
// "onelibrary", "engine"); none gives an empty set.
//
// The lists follow what rekordbox and Engine DJ document as importable,
// and no player was asked: an XDJ-RX2 plays no FLAC although rekordbox
// exports it to a stick. Closed on purpose, like isAudioExtension().
std::set<std::string> importableExtensions(const std::set<std::string> &formats);

// The largest file a filesystem holds, by the lowercase type name the OS
// reports, in any case ("vfat", "msdos", "msdosfs", "fat32": 4 GiB less
// one byte; "fat", "fat16", "fat12": 2 GiB less one); 0 for the rest.
std::uint64_t maxFileBytesFor(const std::string &filesystem);

}  // namespace seabass::domain
