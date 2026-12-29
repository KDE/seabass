// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/analysis_folder_move.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include "application/path_key.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha512.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/anlz_player_stub.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

const char *const Extensions[] = {"DAT", "EXT", "2EX"};

std::string upper(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return text;
}

// "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT" with another extension, in
// the case the .DAT's is spelled: a player's "anlz0000.dat" has its set
// beside it in small letters too, which a disk that tells case apart keeps
// apart.
std::string sibling(const std::string &dat, const std::string &extension)
{
    const bool small = dat.size() >= 3 && std::islower(static_cast<unsigned char>(dat[dat.size() - 3]));
    std::string spelled = extension;
    if (small) {
        std::transform(spelled.begin(), spelled.end(), spelled.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    return dat.substr(0, dat.size() - 3) + spelled;
}

fs::path onStick(const std::string &stickRoot, const std::string &stickPath)
{
    return infrastructure::longPathSafe(seabass::pathFromUtf8(stickRoot) / seabass::pathFromUtf8(stickPath.substr(1)));
}

bool exists(const std::string &stickRoot, const std::string &stickPath)
{
    std::error_code missing;
    return fs::symlink_status(onStick(stickRoot, stickPath), missing).type() != fs::file_type::not_found;
}

// The cues of the set `dat` names, its .DAT's and .EXT's lists together as
// a player reads them; nothing where that cannot be told.
// With `datCues`, also the .DAT's own lists alone, which older players read
// (#551 review, S14): unset where they cannot be read.
std::optional<std::vector<domain::CuePoint>> cuesOfSet(const std::string &stickRoot, const std::string &dat,
                                                       std::optional<std::vector<domain::CuePoint>> *datCues = nullptr)
{
    try {
        infrastructure::rekordbox::FilesystemAnlzSource source(seabass::pathToUtf8(seabass::pathFromUtf8(stickRoot) / "PIONEER"));
        bool damaged = false;
        auto cues = infrastructure::rekordbox::readAnalysisFileCues(source, dat, nullptr, &damaged, datCues);
        if (damaged) {
            return std::nullopt;
        }
        return cues;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// Two sets of rekordbox files keep whole milliseconds: a trip through
// Engine costs one at most. More is a cue someone moved (#551 review, M4).
constexpr double SameCueWithinMs = 1.0;

bool samePlace(double a, double b)
{
    return std::fabs(a - b) <= SameCueWithinMs;
}

// What one cue point is apart from where it is: kind, pad and loop.
bool sameSlot(const domain::CuePoint &a, const domain::CuePoint &b)
{
    return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber;
}

// The same cue point: kind, pad, place, loop and its end, and name. Colour
// never decides cue equality anywhere.
bool sameCuePoint(const domain::CuePoint &a, const domain::CuePoint &b)
{
    return sameSlot(a, b) && samePlace(a.positionMs, b.positionMs) && a.isLoop == b.isLoop
        && (!a.isLoop || samePlace(a.loopEndMs, b.loopEndMs)) && a.comment == b.comment;
}

// The same cue points, each with its own name (#551 review, M3, M4, m7).
bool sameCuesAndNames(const std::vector<domain::CuePoint> &a, const std::vector<domain::CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    std::vector<bool> taken(b.size(), false);
    for (const domain::CuePoint &cue : a) {
        bool found = false;
        for (std::size_t i = 0; i < b.size() && !found; ++i) {
            if (!taken[i] && sameCuePoint(cue, b[i])) {
                taken[i] = true;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

std::string clock(double ms)
{
    const long tenths = std::lround(ms / 100.0);
    char text[32];
    std::snprintf(text, sizeof text, "%ld:%02ld.%ld", tenths / 600, (tenths / 10) % 60, tenths % 10);
    return text;
}

std::string cueName(const domain::CuePoint &cue)
{
    if (cue.kind == domain::CuePoint::Kind::Hot) {
        return std::string(cue.isLoop ? "hot loop " : "hot cue ") + static_cast<char>('A' + cue.hotCueNumber - 1);
    }
    return std::string(cue.isLoop ? "memory loop at " : "memory cue at ") + clock(cue.positionMs);
}

// How two cue points of one pad, or of one place, differ, in words.
std::string howTheyDiffer(const domain::CuePoint &ours, const domain::CuePoint &theirs)
{
    std::vector<std::string> parts;
    if (!samePlace(ours.positionMs, theirs.positionMs)) {
        parts.push_back("is at " + clock(ours.positionMs) + " in the one the library names, at " + clock(theirs.positionMs)
                        + " in the other");
    }
    if (ours.isLoop != theirs.isLoop) {
        parts.push_back(std::string("is a loop only in ") + (ours.isLoop ? "the one the library names" : "the other"));
    } else if (ours.isLoop && !samePlace(ours.loopEndMs, theirs.loopEndMs)) {
        parts.push_back("ends at " + clock(ours.loopEndMs) + " in the one the library names, at " + clock(theirs.loopEndMs)
                        + " in the other");
    }
    if (ours.comment != theirs.comment) {
        parts.push_back("has another name");
    }
    std::string text;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        text += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
    }
    return text;
}

// What differs between the moving set's cue points and the copy's, for a
// DJ to choose by (#551 review, S6, M4): which pads or places, and how.
// By the measure sameCuesAndNames() decides by.
std::string cueDifference(const std::vector<domain::CuePoint> &ours, const std::vector<domain::CuePoint> &theirs)
{
    std::vector<std::string> said;
    std::vector<bool> matched(theirs.size(), false);
    std::vector<bool> settled(ours.size(), false);
    // The same cue point on both sides first: it says nothing.
    for (std::size_t o = 0; o < ours.size(); ++o) {
        for (std::size_t i = 0; i < theirs.size() && !settled[o]; ++i) {
            if (!matched[i] && sameCuePoint(ours[o], theirs[i])) {
                matched[i] = true;
                settled[o] = true;
            }
        }
    }
    // Then a hot cue's own pad, a memory cue's own place.
    for (std::size_t o = 0; o < ours.size(); ++o) {
        if (settled[o]) {
            continue;
        }
        const auto &cue = ours[o];
        const bool hot = cue.kind == domain::CuePoint::Kind::Hot;
        for (std::size_t i = 0; i < theirs.size() && !settled[o]; ++i) {
            if (!matched[i] && sameSlot(cue, theirs[i]) && (hot || samePlace(cue.positionMs, theirs[i].positionMs))) {
                matched[i] = true;
                settled[o] = true;
                said.push_back(cueName(cue) + " " + howTheyDiffer(cue, theirs[i]));
            }
        }
        if (!settled[o]) {
            said.push_back(cueName(cue) + (hot ? " at " + clock(cue.positionMs) : "") + " only in the one the library names");
        }
    }
    for (std::size_t i = 0; i < theirs.size(); ++i) {
        if (!matched[i]) {
            said.push_back(cueName(theirs[i]) + (theirs[i].kind == domain::CuePoint::Kind::Hot ? " at " + clock(theirs[i].positionMs) : "")
                           + " only in the other");
        }
    }
    std::string text;
    for (const auto &one : said) {
        text += (text.empty() ? "" : ", ") + one;
    }
    return text;
}

// What a section is, for saying what differs.
std::string partOf(std::uint32_t fourcc)
{
    char name[5] = {static_cast<char>(fourcc >> 24), static_cast<char>(fourcc >> 16), static_cast<char>(fourcc >> 8),
                    static_cast<char>(fourcc), 0};
    const std::string tag = name;
    if (tag == "PQTZ" || tag == "PQT2") {
        return "beat grid";
    }
    if (tag.starts_with("PWV") || tag == "PWAV") {
        return "waveforms";
    }
    if (tag == "PCOB" || tag == "PCO2") {
        return "cue points";
    }
    if (tag == "PSSI") {
        return "phrases";
    }
    if (tag == "PPTH") {
        return "path";
    }
    return "other analysis (" + tag + ")";
}

// The parts of two analysis sets that differ, each set as its files'
// bytes by extension, both naming the same path: "the beat grid", "a
// .2EX only the other has". The cue points are not compared here: they
// are the same by pad, kind, place and name, never by colour, and the
// caller compares them so. Empty when the rest is the same.
std::vector<std::string> setDifferences(const std::map<std::string, std::string> &ours,
                                        const std::map<std::string, std::string> &theirs)
{
    std::vector<std::string> differ;
    const auto note = [&](const std::string &what) {
        if (std::find(differ.begin(), differ.end(), what) == differ.end()) {
            differ.push_back(what);
        }
    };
    for (const char *extension : Extensions) {
        const auto mine = ours.find(extension);
        const auto other = theirs.find(extension);
        if (mine == ours.end() && other == theirs.end()) {
            continue;
        }
        if (mine == ours.end() || other == theirs.end()) {
            note(std::string("a .") + extension + " only " + (mine == ours.end() ? "the other" : "the one the library names")
                 + " has");
            continue;
        }
        if (mine->second == other->second) {
            continue;
        }
        try {
            const auto a = infrastructure::rekordbox::AnlzFile::fromBytes(mine->second, extension);
            const auto b = infrastructure::rekordbox::AnlzFile::fromBytes(other->second, extension);
            std::map<std::string, std::string> partsA;
            std::map<std::string, std::string> partsB;
            for (const auto &section : a.sections) {
                partsA[partOf(section.fourcc)] += section.rawBytes;
            }
            for (const auto &section : b.sections) {
                partsB[partOf(section.fourcc)] += section.rawBytes;
            }
            partsA.erase("cue points");
            partsB.erase("cue points");
            // Both name the song's place already, perhaps padded otherwise.
            partsA.erase("path");
            partsB.erase("path");
            for (const auto &[part, bytes] : partsA) {
                if (const auto it = partsB.find(part); it == partsB.end() || it->second != bytes) {
                    note(it == partsB.end() ? part + " only in the one the library names" : "the " + part);
                }
            }
            for (const auto &[part, bytes] : partsB) {
                if (!partsA.contains(part)) {
                    note(part + " only in the other");
                }
            }
        } catch (const std::exception &) {
            note(std::string("a .") + extension + " that does not read");
        }
    }
    return differ;
}

}  // namespace

namespace
{

// "/Contents/x.mp3" for a row's file on the stick, which the readers spell
// as the stick root joined with the stored path (trackFilePathOnStick());
// empty when it is not below `rootPrefix` (the root, normalized, with its
// separator). A string test: the check runs over every row.
std::string stickPathOfRow(const std::string &rootPrefix, const std::string &file)
{
    if (file.size() <= rootPrefix.size() || file.compare(0, rootPrefix.size(), rootPrefix) != 0) {
        return {};
    }
    std::string path = "/" + file.substr(rootPrefix.size());
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

std::string rootPrefixOf(const std::string &stickRoot)
{
    std::string root = seabass::pathToUtf8(seabass::pathFromUtf8(stickRoot).lexically_normal().make_preferred());
    if (!root.empty() && root.back() != '/' && root.back() != '\\') {
        root += static_cast<char>(fs::path::preferred_separator);
    }
    return root;
}

}  // namespace

std::vector<MisplacedAnalysis> findMisplacedAnalysis(const std::string &stickRoot, const std::vector<domain::Track> &rekordbox,
                                                     const std::vector<domain::Track> &oneLibrary,
                                                     const std::set<std::uint32_t> &fromCollection)
{
    const std::string root = rootPrefixOf(stickRoot);
    std::vector<MisplacedAnalysis> found;
    std::map<std::string, std::size_t> byDat;  // normalized analysis path -> entry
    std::set<std::string> tracksInPdb;  // normalized track paths export.pdb has
    for (const domain::Track &row : rekordbox) {
        const std::string path = stickPathOfRow(root, row.filePath);
        if (path.empty()) {
            continue;
        }
        tracksInPdb.insert(application::normalizedPathKey(path));
        if (row.analysisFile.empty() || analysisInItsFolder(row.analysisFile, path)) {
            continue;
        }
        const std::string key = application::normalizedPathKey(row.analysisFile);
        if (byDat.contains(key)) {
            continue;  // two rows of one set: listed once, moved together
        }
        MisplacedAnalysis entry;
        entry.trackPath = path;
        entry.dat = row.analysisFile;
        entry.rekordbox = true;
        std::uint32_t id = 0;
        try {
            id = static_cast<std::uint32_t>(std::stoul(row.sourceId));
        } catch (const std::exception &) {
        }
        entry.fromRekordbox = fromCollection.contains(id);
        entry.title = row.title;
        entry.artist = row.artist;
        byDat[key] = found.size();
        found.push_back(std::move(entry));
    }
    for (const domain::Track &row : oneLibrary) {
        if (row.analysisFile.empty()) {
            continue;
        }
        const std::string key = application::normalizedPathKey(row.analysisFile);
        if (const auto it = byDat.find(key); it != byDat.end()) {
            found[it->second].oneLibrary = true;
            continue;
        }
        const std::string path = stickPathOfRow(root, row.filePath);
        if (path.empty() || tracksInPdb.contains(application::normalizedPathKey(path)) || analysisInItsFolder(row.analysisFile, path)) {
            continue;  // export.pdb's row decides where the files of a track it has go
        }
        MisplacedAnalysis entry;
        entry.trackPath = path;
        entry.dat = row.analysisFile;
        entry.oneLibrary = true;
        entry.title = row.title;
        entry.artist = row.artist;
        byDat[key] = found.size();
        found.push_back(std::move(entry));
    }
    return found;
}

std::vector<BackupTarget> analysisMoveBackups(const std::string &stickRoot, const std::string &oldDat,
                                              const AnalysisFolderPlace &place, const std::string &label)
{
    // The backup's names as the rest of the save spells them: the root
    // joined with the stick path, no long-path prefix.
    const auto named = [&](const std::string &stickPath) {
        return seabass::pathToUtf8(seabass::pathFromUtf8(stickRoot) / seabass::pathFromUtf8(stickPath.substr(1)));
    };
    std::vector<BackupTarget> targets;
    for (const char *extension : Extensions) {
        const std::string from = sibling(oldDat, extension);
        std::error_code ec;
        const auto size = fs::file_size(onStick(stickRoot, from), ec);
        if (!ec) {
            targets.push_back({named(from), label});
        }
        if (place.targetDat.empty()) {
            continue;
        }
        const std::string to = sibling(place.targetDat, extension);
        std::error_code toEc;
        if (fs::is_regular_file(onStick(stickRoot, to), toEc)) {
            targets.push_back({named(to), label});
        } else if (!ec) {
            targets.push_back({named(to), label, true, static_cast<std::uint64_t>(size)});
        }
    }
    return targets;
}

bool analysisInItsFolder(const std::string &analyzePath, const std::string &trackPath)
{
    try {
        const std::string folder = infrastructure::rekordbox::anlzFolderFor(trackPath);
        return upper(analyzePath).starts_with(upper(folder + "/"));
    } catch (const std::exception &) {
        return false;
    }
}

AnalysisFolderPlace placeForAnalysis(const std::string &stickRoot, const std::string &trackPath, const std::string &oldDat,
                                     const std::function<bool(const std::string &)> &rowNames,
                                     const std::function<bool(const std::string &)> &listedAt, const std::string &formerPlace)
{
    AnalysisFolderPlace place;
    std::string folder;
    try {
        folder = infrastructure::rekordbox::anlzFolderFor(trackPath);
    } catch (const std::exception &e) {
        place.kind = AnalysisFolderPlace::Kind::NoFolder;
        place.why = std::string("its path cannot be written into analysis files (") + e.what() + ")";
        return place;
    }
    if (!exists(stickRoot, oldDat)) {
        place.kind = AnalysisFolderPlace::Kind::NothingToMove;
        place.why = oldDat + " is not on the stick";
        return place;
    }
    // Every file of the moving set read and given the track's path first
    // (#551 review, M2): one that does not read, or does not take the path
    // (empty, as a pulled stick leaves it, or damaged), leaves the set
    // where it is, and nothing is written for it.
    std::map<std::string, std::string> ours;
    std::string datBytes;
    for (const char *extension : Extensions) {
        const std::string from = sibling(oldDat, extension);
        if (!exists(stickRoot, from)) {
            continue;
        }
        const std::optional<std::string> bytes = infrastructure::readWholeFile(onStick(stickRoot, from));
        if (!bytes) {
            place.kind = AnalysisFolderPlace::Kind::CannotTell;
            place.why = from + " cannot be read";
            return place;
        }
        const std::optional<std::string> named = withAnlzPlace(*bytes, trackPath);
        if (!named) {
            place.kind = AnalysisFolderPlace::Kind::CannotTell;
            place.why = from + (bytes->empty() ? std::string(" is empty") : std::string(" is damaged: the song's path cannot be written into it"));
            return place;
        }
        if (std::string(extension) == "DAT") {
            datBytes = *bytes;
        }
        ours[extension] = *named;
    }
    // A library that does not read whole names every file and lists every
    // place (#551 review, S9, M5): which files of the folder are a row's,
    // and whose song the set is, cannot be told then.
    if (rowNames(ReadsWholeProbe) || (listedAt && listedAt(ReadsWholeProbe))) {
        place.kind = AnalysisFolderPlace::Kind::CannotTell;
        place.why = "a library on the stick does not read whole, so which analysis files its entries name cannot be told";
        return place;
    }
    // Another song's analysis (#551 review, S2): its path names a file the
    // library lists, other than this song's own (or the place a relinked
    // song had). Moved under this song, a player would show its grid and
    // cue points for this song.
    if (listedAt) {
        const std::optional<std::string> owner = anlzPlaceOf(datBytes);
        const auto key = [](const std::string &path) { return application::normalizedPathKey(path); };
        if (owner && !owner->empty() && key(*owner) != key(trackPath) && (formerPlace.empty() || key(*owner) != key(formerPlace))
            && listedAt(*owner)) {
            place.kind = AnalysisFolderPlace::Kind::AnotherSongs;
            place.why = oldDat + " is the analysis of another song on the stick, " + *owner;
            return place;
        }
    }
    const bool hasCueList = ours.contains("EXT");
    std::optional<std::vector<domain::CuePoint>> ourDatCues;
    place.ourCues = cuesOfSet(stickRoot, oldDat, &ourDatCues);
    const std::string ownCues = !place.ourCues ? (hasCueList ? std::string(", and its own cannot be read")
                                                             : std::string(", and it has no .EXT with cue points of its own"))
                                               : std::string(" where its own are");

    // What the folder holds, by the names a row would spell.
    std::vector<std::string> inFolder;
    std::error_code ec;
    const fs::path where = onStick(stickRoot, folder);
    if (fs::symlink_status(where, ec).type() != fs::file_type::not_found) {
        for (fs::directory_iterator it(where, ec), end; !ec && it != end; it.increment(ec)) {
            inFolder.push_back(folder + "/" + seabass::pathToUtf8(it->path().filename()));
        }
        if (ec) {
            place.kind = AnalysisFolderPlace::Kind::CannotTell;
            place.why = "what is already in " + folder + " cannot be read (" + ec.message() + ")";
            return place;
        }
    }
    std::sort(inFolder.begin(), inFolder.end());
    std::unordered_set<std::string> used;
    for (const std::string &name : inFolder) {
        used.insert(name);
    }
    for (const std::string &name : inFolder) {
        if (name.size() < 4 || upper(name.substr(name.size() - 4)) != ".DAT") {
            continue;
        }
        if (rowNames(name)) {
            continue;  // a row's: taken
        }
        const std::optional<std::string> bytes = infrastructure::readWholeFile(onStick(stickRoot, name));
        if (!bytes) {
            continue;  // not known to be free: taken
        }
        const std::string stem = name.substr(0, name.size() - 3);
        const bool lone = !exists(stickRoot, stem + "EXT") && !exists(stickRoot, stem + "2EX") && !exists(stickRoot, stem + "ext")
            && !exists(stickRoot, stem + "2ex");
        if (lone) {
            using Stub = infrastructure::rekordbox::PlayerAnlzStub::Kind;
            const auto found = infrastructure::rekordbox::playerAnlzStubFor(*bytes, trackPath);
            if (found.kind == Stub::NotTheTrack) {
                continue;
            }
            place.targetDat = name;
            place.theirCues = found.cues;
            if (found.kind == Stub::StubCuesUnreadable || found.kind == Stub::KeptWithGrid) {
                place.kind = AnalysisFolderPlace::Kind::PlayerFileKept;
                place.theirCues.reset();
                place.why = name + " holds cue points a player saved for it"
                    + (found.kind == Stub::KeptWithGrid ? ", with a beat grid of its own" : " that do not decode");
                return place;
            }
            if (!found.cues.empty() && (!place.ourCues || infrastructure::rekordbox::cuesClash(*place.ourCues, found.cues))) {
                place.kind = AnalysisFolderPlace::Kind::PlayerFileKept;
                place.why = name + " holds cue points a player saved for it" + ownCues;
                return place;
            }
            place.kind = AnalysisFolderPlace::Kind::PlayerFile;
            place.why = name + " is a player's own file for it"
                + (found.cues.empty() ? std::string() : ", with " + std::to_string(found.cues.size()) + " cue point(s) carried over");
            return place;
        }
        if (!anlzNamesPlace(*bytes, trackPath)) {
            continue;  // another track's set
        }
        // A whole set of this same track that no row names: a copy made by
        // hand, or a set an earlier export left behind. The same analysis
        // only when every file of it is, byte for byte, with the path
        // written in (#551 review, M3): a grid the DJ corrected, waveforms,
        // phrases or a file only one has make it another one.
        place.targetDat = name;
        std::optional<std::vector<domain::CuePoint>> theirDatCues;
        place.theirCues = cuesOfSet(stickRoot, name, &theirDatCues);
        std::map<std::string, std::string> theirs;
        bool theirsRead = true;
        for (const char *extension : Extensions) {
            const std::string file = sibling(name, extension);
            if (!exists(stickRoot, file)) {
                continue;
            }
            const auto read = infrastructure::readWholeFile(onStick(stickRoot, file));
            theirsRead = theirsRead && read.has_value();
            if (read) {
                theirs[extension] = *read;
            }
        }
        std::vector<std::string> differ = theirsRead ? setDifferences(ours, theirs) : std::vector<std::string>{"a file of it that cannot be read"};
        // Which cue points differ, by pad and place (#551 review, S6).
        if (!place.ourCues || !place.theirCues) {
            differ.push_back("whose cue points are the DJ's cannot be told");
        } else if (!sameCuesAndNames(*place.ourCues, *place.theirCues)) {
            const std::string cues = cueDifference(*place.ourCues, *place.theirCues);
            differ.push_back(cues.empty() ? std::string("the cue points") : "the cue points (" + cues + ")");
        }
        // The .DAT's own list, which older players read, by the same
        // measure (#551 review, S14).
        if (ourDatCues.has_value() != theirDatCues.has_value()) {
            differ.push_back(std::string("the .DAT's own cue points, which older players read, can be read in ")
                             + (ourDatCues ? "the one the library names" : "the other") + " only");
        } else if (ourDatCues && !sameCuesAndNames(*ourDatCues, *theirDatCues)) {
            const std::string cues = cueDifference(*ourDatCues, *theirDatCues);
            differ.push_back(std::string("the .DAT's own cue points, which older players read")
                             + (cues.empty() ? std::string() : " (" + cues + ")"));
        }
        if (differ.empty()) {
            place.kind = AnalysisFolderPlace::Kind::SameCopy;
            place.why = name + " is another copy of the same analysis";
            return place;
        }
        for (const std::string &one : differ) {
            place.differs += (place.differs.empty() ? "" : "; ") + one;
        }
        place.kind = AnalysisFolderPlace::Kind::Conflict;
        place.why = name + " is another analysis of it: " + place.differs;
        return place;
    }
    // A number a row names is taken too, its files there or not.
    for (std::size_t n = 0; n < inFolder.size() + 64 && n < 10000; ++n) {
        char name[16];
        std::snprintf(name, sizeof name, "/ANLZ%04zu.DAT", n);
        if (rowNames(folder + name)) {
            used.insert(folder + name);
        }
    }
    try {
        place.targetDat = infrastructure::rekordbox::newAnlzPathFor(trackPath, used);
    } catch (const std::exception &e) {
        place.kind = AnalysisFolderPlace::Kind::CannotTell;
        place.why = std::string("no free name in ") + folder + " (" + e.what() + ")";
        return place;
    }
    place.kind = AnalysisFolderPlace::Kind::Free;
    return place;
}

std::function<bool(const std::string &)> libraryRowsNaming(const std::string &pioneerRoot)
{
    struct Named
    {
        std::shared_ptr<infrastructure::rekordbox::AnlzPathIndex> pdb;
        std::unordered_set<std::string> oneLibrary;
        bool all = false;
    };
    auto named = std::make_shared<Named>();
    std::error_code missing;
    try {
        if (fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb"), missing).type()
            != fs::file_type::not_found) {
            named->pdb = std::make_shared<infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot);
            // Rows on a page that is not the table's own are not read: what
            // they name is not known, so every path counts as named
            // (#551 review, S1).
            named->all = named->pdb->sawForeignPage();
        }
        const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot);
        if (fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(db)), missing).type() != fs::file_type::not_found) {
            for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryAnalysisPaths(pioneerRoot)) {
                named->oneLibrary.insert(application::normalizedPathKey(path));
            }
        }
    } catch (const std::exception &) {
        named->all = true;
    }
    return [named](const std::string &analyzePath) {
        return named->all || (named->pdb && named->pdb->names(analyzePath))
            || named->oneLibrary.contains(application::normalizedPathKey(analyzePath));
    };
}

std::function<bool(const std::string &)> libraryFilesListed(const std::string &pioneerRoot)
{
    struct Listed
    {
        std::shared_ptr<infrastructure::rekordbox::AnlzPathIndex> pdb;
        std::unordered_set<std::string> oneLibrary;
        bool all = false;
    };
    auto listed = std::make_shared<Listed>();
    std::error_code missing;
    try {
        if (fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb"), missing).type()
            != fs::file_type::not_found) {
            listed->pdb = std::make_shared<infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot);
            listed->all = listed->pdb->sawForeignPage();
        }
        const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot);
        if (fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(db)), missing).type() != fs::file_type::not_found) {
            for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryContentPaths(pioneerRoot)) {
                listed->oneLibrary.insert(application::normalizedPathKey(path));
            }
        }
    } catch (const std::exception &) {
        listed->all = true;
    }
    return [listed](const std::string &place) {
        return listed->all || (listed->pdb && listed->pdb->listsFile(place))
            || listed->oneLibrary.contains(application::normalizedPathKey(place));
    };
}

bool writeAnalysisAtPlace(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                          const std::string &trackPath, const std::string &oldDat, const AnalysisFolderPlace &place,
                          AnalysisMoveChoice choice, AnalysisSetDigests *copied)
{
    using Kind = AnalysisFolderPlace::Kind;
    const bool moves = place.kind == Kind::Free || place.kind == Kind::PlayerFile || place.kind == Kind::SameCopy
        || (place.kind == Kind::Conflict && choice == AnalysisMoveChoice::UseNamed);
    if (!moves || place.targetDat.empty()) {
        return false;
    }
    // Every file of the set, renamed for the path, before anything is written.
    std::map<std::string, std::string> renamed;
    AnalysisSetDigests read;
    for (const char *extension : Extensions) {
        const std::string from = sibling(oldDat, extension);
        const std::optional<std::string> bytes = infrastructure::readWholeFile(onStick(stickRoot, from));
        if (!bytes) {
            if (std::string(extension) == "DAT") {
                throw std::runtime_error(from + " could not be read");
            }
            continue;
        }
        read[extension] = infrastructure::hashing::Sha512::of(*bytes);
        const std::optional<std::string> named = withAnlzPlace(*bytes, trackPath);
        if (!named) {
            throw std::runtime_error(from + " could not be given the track's path " + trackPath);
        }
        renamed[extension] = *named;
    }
    // What is at the place now: backed up; what is not there yet: noted,
    // so Undo removes it.
    for (const char *extension : Extensions) {
        const std::string to = sibling(place.targetDat, extension);
        const std::string file = seabass::pathToUtf8(onStick(stickRoot, to));
        if (exists(stickRoot, to)) {
            ctx.backupOnce(file, label);
        } else if (renamed.contains(extension)) {
            ctx.backupOnceRemovable(file, label);
        }
    }
    for (const char *extension : Extensions) {
        const std::string to = sibling(place.targetDat, extension);
        const fs::path file = onStick(stickRoot, to);
        if (const auto bytes = renamed.find(extension); bytes != renamed.end()) {
            // Only while the stick is there: a pulled stick's mount point is the computer's own disk.
            if (std::error_code ec; !infrastructure::paths::makeFolderOnStick(file.parent_path(), seabass::pathFromUtf8(stickRoot), ec)) {
                throw std::runtime_error("could not make the folder for " + to + ": " + ec.message());
            }
            if (!infrastructure::writeFileDurablyAtomic(seabass::pathToUtf8(file), bytes->second)) {
                throw std::runtime_error("could not write " + to);
            }
        } else if (exists(stickRoot, to)) {
            // A file of the set replaced that the moving set does not
            // have: it would name the track beside the set's own.
            std::string failure;
            if (!infrastructure::removeEntry(file, failure)) {
                throw std::runtime_error("could not remove " + to + ": " + failure);
            }
        }
    }
    // A player's cues beside the set's own (#550).
    if (place.kind == Kind::PlayerFile && place.theirCues && !place.theirCues->empty() && place.ourCues) {
        std::vector<domain::CuePoint> cues = *place.ourCues;
        cues.insert(cues.end(), place.theirCues->begin(), place.theirCues->end());
        infrastructure::rekordbox::RekordboxCueWriter writer(seabass::pathToUtf8(seabass::pathFromUtf8(stickRoot) / "PIONEER"));
        writer.setWritesCueNames(true);  // the names the set has already
        if (!writer.writeCuesToAnalysisFile(place.targetDat, cues)) {
            throw std::runtime_error("the cue points of the player's file could not be written into " + place.targetDat);
        }
    }
    if (copied) {
        *copied = std::move(read);
    }
    return true;
}

namespace
{

// The old sets one save removes after its commit, each with the change
// that moved it away.
struct OldAnalysisSets
{
    struct Set
    {
        std::string stickRoot;
        std::string label;
        std::string dat;
        QString changeId;
        // Each file's bytes as they were copied, by extension: a file whose
        // bytes are others after the commit was written after the copy,
        // and stays (#551 review, M1, m12).
        AnalysisSetDigests copied;
    };
    std::shared_ptr<std::vector<Set>> sets = std::make_shared<std::vector<Set>>();
};

void removeLanded(SaveContext &ctx, const std::vector<OldAnalysisSets::Set> &sets, const SaveContext::AfterCommit &after)
{
    std::vector<const OldAnalysisSets::Set *> landed;
    for (const auto &set : sets) {
        if (after.appliedIds.contains(set.changeId) && !after.skippedIds.contains(set.changeId)
            && !after.leftAloneIds.contains(set.changeId)) {
            landed.push_back(&set);
        }
    }
    if (landed.empty()) {
        return;
    }
    // A write of this save that never reached the stick (#542, #551 review
    // S5): what the rows name cannot be known, so the old files stay.
    // The commit's writes flushed first: the old files go only once the
    // stick has the rows that name the new ones, and this runs before the
    // save's own last flush.
    bool lost = ctx.aFlushWasLost();
    if (!lost) {
        std::error_code flushError;
        lost = infrastructure::flushFilesystemOfChecked(landed.front()->stickRoot, flushError) == infrastructure::FilesystemFlush::Failed
            || ctx.aFlushWasLost();
    }
    if (lost) {
        for (const auto *set : landed) {
            ctx.log().record(set->label + ": " + set->dat + " stays: a write of this save did not reach the stick");
        }
        ctx.addSummaryNote(QStringLiteral("A write of this save did not reach the stick, so the old analysis files "
                                          "of the songs moved stay where they were."));
        return;
    }
    // Another program wrote a library during the save (#514, #551 review
    // M6): read now, it shows through Seabass's own log, which is set aside
    // only after this. Its own rows may name the old files. Asked again
    // before each file: a removal can wait for one another program has
    // open, and a library written in that wait counts the same (S15).
    // A database it had open may have been changed with nothing to prove it
    // (#543): the files stay as well, and what is said claims no more.
    bool proven = false;
    const auto othersWrote = [&ctx, &proven](const std::string &stickRoot) {
        const fs::path pioneer = seabass::pathFromUtf8(stickRoot) / "PIONEER";
        bool wrote = false;
        for (const std::string &library : {seabass::pathToUtf8(pioneer / "rekordbox" / "export.pdb"),
                                           infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(pioneer))}) {
            const bool its = ctx.changedByOthers(library);
            wrote = wrote || its;
            proven = proven || (its && !ctx.onlyMayHaveChanged({library}));
        }
        return wrote;
    };
    const auto keepTheRest = [&](std::size_t from) {
        for (std::size_t i = from; i < landed.size(); ++i) {
            ctx.log().record(landed[i]->label + ": " + landed[i]->dat + " stays: another program "
                             + (proven ? "changed a library of the stick during the save"
                                       : "had a library of the stick open during the save and may have changed it"));
        }
        ctx.addSummaryNote((proven ? QStringLiteral("Another program changed the stick's library during this save")
                                   : QStringLiteral("Another program had the stick's library open during this save and may have changed it"))
                           + QStringLiteral(", so the old analysis files of the songs moved stay where they were: its "
                                            "entries may still name them."));
    };
    for (const auto *set : landed) {
        if (othersWrote(set->stickRoot)) {
            keepTheRest(0);
            return;
        }
    }
    // What the libraries name now, as the commit left them: a file one
    // still names stays. Either that cannot be read: every file stays.
    std::map<std::string, std::unique_ptr<infrastructure::rekordbox::AnlzPathIndex>> pdb;
    std::map<std::string, std::set<std::string>> oneLibrary;
    for (std::size_t at = 0; at < landed.size(); ++at) {
        const auto *set = landed[at];
        const std::string pioneer = seabass::pathToUtf8(seabass::pathFromUtf8(set->stickRoot) / "PIONEER");
        bool named = false;
        try {
            std::error_code missing;
            if (fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(pioneer) / "rekordbox" / "export.pdb"), missing).type()
                != fs::file_type::not_found) {
                auto &index = pdb[pioneer];
                if (!index) {
                    index = std::make_unique<infrastructure::rekordbox::AnlzPathIndex>(pioneer);
                }
                // Rows it could not read may name the file (#551 review, S1).
                if (index->sawForeignPage()) {
                    throw std::runtime_error("export.pdb has rows on a page that is not its table's own");
                }
                named = index->names(set->dat);
            }
            const std::string db = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer);
            if (!named && fs::symlink_status(infrastructure::longPathSafe(seabass::pathFromUtf8(db)), missing).type() != fs::file_type::not_found) {
                if (!oneLibrary.contains(pioneer)) {
                    auto &keys = oneLibrary[pioneer];
                    for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryAnalysisPaths(pioneer)) {
                        keys.insert(application::normalizedPathKey(path));
                    }
                }
                named = oneLibrary[pioneer].contains(application::normalizedPathKey(set->dat));
            }
        } catch (const std::exception &e) {
            ctx.log().record(set->label + ": " + set->dat + " stays: what the libraries name could not be read (" + e.what() + ")");
            continue;
        }
        if (named) {
            ctx.log().record(set->label + ": " + set->dat + " stays: another row still names it");
            continue;
        }
        std::string changed;
        for (const char *extension : Extensions) {
            const std::string file = sibling(set->dat, extension);
            const auto was = set->copied.find(extension);
            const bool there = exists(set->stickRoot, file);
            if (!there && was == set->copied.end()) {
                continue;
            }
            const auto bytes = there ? infrastructure::readWholeFile(onStick(set->stickRoot, file)) : std::nullopt;
            if (was == set->copied.end() || !bytes || infrastructure::hashing::Sha512::of(*bytes) != was->second) {
                changed += (changed.empty() ? "" : ", ") + file;
            }
        }
        if (!changed.empty()) {
            ctx.log().record(set->label + ": " + set->dat + " stays: " + changed + " changed after the set was copied");
            ctx.addSummaryNote(QStringLiteral("The old analysis files %1 changed after they were copied to the song's "
                                              "folder, so they stay on the stick.")
                                   .arg(QString::fromStdString(sibling(set->dat, "*"))));
            continue;
        }
        if (ctx.wentWithoutUndoCopy()) {
            ctx.aboutToRemoveForGood();
        }
        std::string stayed;
        std::string removed;
        const auto partly = [&] {
            if (!removed.empty()) {
                ctx.log().record(set->label + ": of the old analysis files only " + removed + " was removed");
            }
        };
        for (const char *extension : Extensions) {
            const std::string file = sibling(set->dat, extension);
            if (!exists(set->stickRoot, file)) {
                continue;
            }
            if (othersWrote(set->stickRoot)) {
                partly();
                keepTheRest(at);
                return;
            }
            if (oldAnalysisRemovalForTesting()) {
                oldAnalysisRemovalForTesting()(seabass::pathToUtf8(onStick(set->stickRoot, file)));
            }
            // Asked before every try (#577): a file written while Seabass
            // waited for another program, or for a stick that went, stays.
            const auto was = set->copied.find(extension);
            const std::string path = seabass::pathToUtf8(onStick(set->stickRoot, file));
            bool anothers = false;
            bool othersWroteMeanwhile = false;
            const auto mayRemove = [&]() {
                if (othersWrote(set->stickRoot)) {
                    othersWroteMeanwhile = true;
                    return infrastructure::MayReplace::CannotTell;
                }
                if (was == set->copied.end()) {
                    return infrastructure::MayReplace::CannotTell;
                }
                const auto bytes = infrastructure::readWholeFile(seabass::pathFromUtf8(path));
                if (!bytes) {
                    return infrastructure::MayReplace::CannotTell;
                }
                if (infrastructure::hashing::Sha512::of(*bytes) != was->second) {
                    anothers = true;
                    return infrastructure::MayReplace::Changed;
                }
                return infrastructure::MayReplace::Yes;
            };
            std::string failure;
            if (!infrastructure::removeWhileOpen(path, failure, mayRemove)) {
                if (othersWroteMeanwhile) {
                    partly();
                    keepTheRest(at);
                    return;
                }
                if (failure.empty()) {
                    failure = infrastructure::lastReplaceNote();
                }
                if (failure.empty()) {
                    failure = infrastructure::whyNotWritten();
                }
                ctx.log().record(set->label + ": " + file + " could not be removed and stays ("
                                 + (anothers ? std::string("it changed while Seabass waited") : failure) + ")");
                stayed += (stayed.empty() ? "" : ", ") + file;
                continue;
            }
            removed += (removed.empty() ? "" : ", ") + file;
        }
        // Only what went (#551 review, m14).
        ctx.log().record(set->label + (stayed.empty() ? ": removed the old analysis files " + sibling(set->dat, "*")
                                                      : ": removed the old analysis files " + sibling(set->dat, "*") + " but " + stayed));
    }
}

}  // namespace

void queueOldAnalysisRemoval(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                             const std::string &oldDat, const QString &changeId, AnalysisSetDigests copied)
{
    for (const char *extension : Extensions) {
        const std::string file = sibling(oldDat, extension);
        if (exists(stickRoot, file)) {
            ctx.backupOnce(seabass::pathToUtf8(onStick(stickRoot, file)), label);
        }
    }
    auto &queued = ctx.sharedForWholeSave<OldAnalysisSets>("analysis-folder-move:old-sets", [&ctx]() {
        auto made = std::make_unique<OldAnalysisSets>();
        std::shared_ptr<std::vector<OldAnalysisSets::Set>> sets = made->sets;
        SaveContext *context = &ctx;
        ctx.onAfterCommit([context, sets](const SaveContext::AfterCommit &after) { removeLanded(*context, *sets, after); });
        return made;
    });
    queued.sets->push_back({stickRoot, label, oldDat, changeId, std::move(copied)});
}

std::function<void(const std::string &file)> &oldAnalysisRemovalForTesting()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

std::uintmax_t analysisSetBytes(const std::string &stickRoot, const std::string &oldDat)
{
    std::uintmax_t bytes = 0;
    for (const char *extension : Extensions) {
        std::error_code ec;
        const auto size = fs::file_size(onStick(stickRoot, sibling(oldDat, extension)), ec);
        if (!ec) {
            bytes += size;
        }
    }
    return bytes;
}

}  // namespace seabass::gui
