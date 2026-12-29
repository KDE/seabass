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
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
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

// "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT" with another extension.
std::string sibling(const std::string &dat, const std::string &extension)
{
    return dat.substr(0, dat.size() - 3) + extension;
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
std::optional<std::vector<domain::CuePoint>> cuesOfSet(const std::string &stickRoot, const std::string &dat)
{
    try {
        infrastructure::rekordbox::FilesystemAnlzSource source(seabass::pathToUtf8(seabass::pathFromUtf8(stickRoot) / "PIONEER"));
        bool damaged = false;
        auto cues = infrastructure::rekordbox::readAnalysisFileCues(source, dat, nullptr, &damaged);
        if (damaged) {
            return std::nullopt;
        }
        return cues;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// The same cues: each of one list has one of the other at its place, of
// its kind, pad and loop. Neither colour nor name decides (a colour never
// decides cue equality anywhere).
bool sameCues(const std::vector<domain::CuePoint> &a, const std::vector<domain::CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    std::vector<bool> taken(b.size(), false);
    for (const domain::CuePoint &cue : a) {
        bool found = false;
        for (std::size_t i = 0; i < b.size() && !found; ++i) {
            const domain::CuePoint &other = b[i];
            if (taken[i] || other.kind != cue.kind || other.hotCueNumber != cue.hotCueNumber || other.isLoop != cue.isLoop
                || std::fabs(other.positionMs - cue.positionMs) >= domain::CueFallbackToleranceMs
                || (cue.isLoop && std::fabs(other.loopEndMs - cue.loopEndMs) >= domain::CueFallbackToleranceMs)) {
                continue;
            }
            taken[i] = true;
            found = true;
        }
        if (!found) {
            return false;
        }
    }
    return true;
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
                                     const std::function<bool(const std::string &)> &rowNames)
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
    place.ourCues = cuesOfSet(stickRoot, oldDat);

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
                place.why = name + " holds cue points a player saved for it"
                    + (place.ourCues ? std::string(" where its own are") : std::string(", and its own cannot be read"));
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
        // hand, or a set an earlier export left behind.
        place.targetDat = name;
        place.theirCues = cuesOfSet(stickRoot, name);
        if (place.ourCues && place.theirCues && sameCues(*place.ourCues, *place.theirCues)) {
            place.kind = AnalysisFolderPlace::Kind::SameCopy;
            place.why = name + " is another copy of its analysis, with the same cue points";
        } else {
            place.kind = AnalysisFolderPlace::Kind::Conflict;
            place.why = name + " is another copy of its analysis"
                + (!place.ourCues || !place.theirCues ? std::string(", and whose cue points are the DJ's cannot be told")
                                                      : std::string(", with other cue points"));
        }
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

bool writeAnalysisAtPlace(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                          const std::string &trackPath, const std::string &oldDat, const AnalysisFolderPlace &place,
                          AnalysisMoveChoice choice)
{
    using Kind = AnalysisFolderPlace::Kind;
    const bool moves = place.kind == Kind::Free || place.kind == Kind::PlayerFile || place.kind == Kind::SameCopy
        || (place.kind == Kind::Conflict && choice == AnalysisMoveChoice::UseNamed);
    if (!moves || place.targetDat.empty()) {
        return false;
    }
    // Every file of the set, renamed for the path, before anything is written.
    std::map<std::string, std::string> renamed;
    for (const char *extension : Extensions) {
        const std::string from = sibling(oldDat, extension);
        const std::optional<std::string> bytes = infrastructure::readWholeFile(onStick(stickRoot, from));
        if (!bytes) {
            if (std::string(extension) == "DAT") {
                throw std::runtime_error(from + " could not be read");
            }
            continue;
        }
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
    // What the libraries name now, as the commit left them: a file one
    // still names stays. Either that cannot be read: every file stays.
    std::map<std::string, std::unique_ptr<infrastructure::rekordbox::AnlzPathIndex>> pdb;
    std::map<std::string, std::set<std::string>> oneLibrary;
    for (const auto *set : landed) {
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
        if (ctx.wentWithoutUndoCopy()) {
            ctx.aboutToRemoveForGood();
        }
        for (const char *extension : Extensions) {
            const std::string file = sibling(set->dat, extension);
            if (!exists(set->stickRoot, file)) {
                continue;
            }
            if (oldAnalysisRemovalForTesting()) {
                oldAnalysisRemovalForTesting()(seabass::pathToUtf8(onStick(set->stickRoot, file)));
            }
            std::string failure;
            if (!infrastructure::removeEntry(onStick(set->stickRoot, file), failure)) {
                ctx.log().record(set->label + ": " + file + " could not be removed and stays (" + failure + ")");
            }
        }
        ctx.log().record(set->label + ": removed the old analysis files " + sibling(set->dat, "*"));
    }
}

}  // namespace

void queueOldAnalysisRemoval(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                             const std::string &oldDat, const QString &changeId)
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
    queued.sets->push_back({stickRoot, label, oldDat, changeId});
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
