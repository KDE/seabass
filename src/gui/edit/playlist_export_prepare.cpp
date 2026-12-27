// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/playlist_export_prepare.hpp"

#include "gui/product_names.hpp"

#include <QStorageInfo>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>

#include "application/path_key.hpp"
#include "application/playlist_name_rule.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "application/ports/track_tag_reader.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/playlist_choice.hpp"
#include "domain/product_names.hpp"
#include "domain/stick_track_matching.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_import_plan.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include "infrastructure/undo_fingerprint.hpp"

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#include "infrastructure/audio/taglib_tag_reader.hpp"
#endif

namespace seabass::gui
{

namespace playlist_export_rules
{

namespace
{

bool isDriveLetter(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

char lowerAscii(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

}  // namespace

std::string placeUnder(const std::string &file, const std::string &root)
{
    if (root.empty()) {
        return {};
    }
    // A catalog spells its file paths with the platform's own separators
    // (backslashes on Windows, trackFilePathOnStick's make_preferred),
    // while the root here is generic. Fold the file's spelling the way
    // std::filesystem does on this platform, so both sides compare in one
    // spelling. On POSIX no separator is converted: a backslash is a file
    // name character and stays what it is (repeated slashes do collapse).
    const std::string f = pathToGenericUtf8(pathFromUtf8(file));
    const std::string base = root.back() == '/' ? root : root + "/";
    if (f.size() <= base.size()) {
        return {};
    }
    // "E:/" and "e:/" are one drive; the rest compares as it is.
    std::size_t from = 0;
    if (base.size() >= 2 && base[1] == ':' && isDriveLetter(base[0])) {
        if (f[1] != ':' || lowerAscii(f[0]) != lowerAscii(base[0])) {
            return {};
        }
        from = 2;
    }
    if (f.compare(from, base.size() - from, base, from) != 0) {
        return {};
    }
    return f.substr(base.size());
}

std::string underRoot(const std::string &root, const std::string &place)
{
    return (!root.empty() && root.back() == '/' ? root : root + "/") + place;
}

std::string libraryDisagreement(const std::vector<std::pair<std::string, std::vector<std::string>>> &filesBy,
                                const std::string &followed)
{
    // In the playlist's order, a repeat kept: two libraries agree only
    // when they list the same entries in the same order.
    const auto keysOf = [](const std::vector<std::string> &files) {
        std::vector<std::string> keys;
        for (const std::string &file : files) {
            keys.push_back(application::normalizedPathKey(file));
        }
        return keys;
    };
    const auto sorted = [](std::vector<std::string> keys) {
        std::sort(keys.begin(), keys.end());
        return keys;
    };
    std::vector<std::string> followedKeys;
    for (const auto &[format, files] : filesBy) {
        if (format == followed) {
            followedKeys = keysOf(files);
        }
    }
    bool disagree = false;
    bool sameEntries = true;
    std::string counts;
    for (const auto &[format, files] : filesBy) {
        const std::vector<std::string> keys = keysOf(files);
        if (keys != followedKeys) {
            disagree = true;
            sameEntries = sameEntries && sorted(keys) == sorted(followedKeys);
        }
        counts += (counts.empty() ? "" : ", ") + domain::catalogDisplayName(format) + " " + std::to_string(files.size());
    }
    if (!disagree) {
        return {};
    }
    return (sameEntries ? "This stick's libraries hold the playlist's tracks in another order ("
                        : "This stick's libraries hold other tracks in the playlist (")
           + counts + "). The export follows " + domain::catalogDisplayName(followed) + ".";
}

FoundPlaylist findPlaylist(const std::vector<std::pair<std::string, std::vector<PlaylistPathsRead::Node>>> &nodesBy,
                           const std::string &playlist, const std::string &picked)
{
    using Node = PlaylistPathsRead::Node;
    std::vector<std::pair<std::string, std::vector<const Node *>>> namedBy;
    for (const auto &[format, nodes] : nodesBy) {
        std::vector<const Node *> named;
        for (const Node &node : nodes) {
            // Listed by its path and its place, it is that one of several.
            if ((node.path == playlist || domain::playlistPathListedAs(playlist, node.titles) != playlist)
                && !(node.folder && format != "engine")) {
                named.push_back(&node);
            }
        }
        if (!named.empty()) {
            namedBy.emplace_back(format, std::move(named));
        }
    }
    // The library it was picked in says which one is meant.
    std::stable_partition(namedBy.begin(), namedBy.end(), [&](const auto &library) { return library.first == picked; });

    FoundPlaylist found;
    for (auto &[format, named] : namedBy) {
        if (named.size() > 1 && (picked.empty() || format == picked)) {
            found.refusal = "This stick has two playlists listed as \"" + playlist + "\" in "
                            + domain::catalogDisplayName(format)
                            + ", and which one to export cannot be told. Rename one of them first.";
            return found;
        }
        if (named.size() > 1 && !found.titles.empty()) {
            // Beside the one picked: its titles may tell them apart.
            std::vector<const Node *> same;
            std::copy_if(named.begin(), named.end(), std::back_inserter(same),
                         [&](const Node *node) { return node->titles == found.titles; });
            if (same.size() == 1) {
                named = same;
            }
        }
        if (named.size() > 1) {
            found.unclear.push_back(format);
            continue;
        }
        if (found.titles.empty()) {
            found.titles = named.front()->titles;
        }
        if (named.front()->titles == found.titles) {
            found.holding.insert(format);
            found.ids[format] = named.front()->id;
        } else {
            found.otherTitles.push_back(format);
        }
    }
    return found;
}

void sortEntries(std::vector<std::pair<int, std::string>> &entries)
{
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        if (a.first != b.first) {
            return a.first < b.first;
        }
        return application::normalizedPathKey(a.second) < application::normalizedPathKey(b.second);
    });
}

bool importAnyway(double knownSeconds, const std::string *unsureChoice)
{
    return knownSeconds > 0.0 || (unsureChoice != nullptr && *unsureChoice == "copy");
}

bool askAboutAlike(PlaylistExportRow &row, const std::string &alikeOnB, const PlaylistExportChoices &choices)
{
    row.status = PlaylistExportRow::Status::Unsure;
    if (alikeOnB.empty()) {
        // B lists the song, but its file is gone, or a Mac cannot open it
        // (#477): nothing of B's to put into the playlist. Copy it, or
        // leave it out.
        row.reason = "the other stick lists a track of the same title, artist and length, but its file is missing there or cannot be opened";
        row.candidates.clear();
    } else {
        row.reason = "the other stick has a track of the same title and artist and a length alike";
        row.candidates = {{alikeOnB, "another name, but the same title, artist and length"}};
    }
    row.answered = false;
    row.choice.clear();
    const auto chosen = choices.unsure.find(row.sourceFile);
    if (chosen != choices.unsure.end() && (chosen->second.empty() || chosen->second == alikeOnB)) {
        row.answered = true;
        row.choice = chosen->second;
        row.targetFile = chosen->second;
        return false;
    }
    return true;
}

std::string librariesNamed(const std::vector<std::string> &formats)
{
    std::string libraries;
    for (const std::string &format : formats) {
        libraries += (libraries.empty() ? "" : ", ") + domain::catalogDisplayName(format);
    }
    return libraries;
}

std::string newNameUnreadable(const std::vector<std::string> &formats)
{
    return "The other stick's playlists could not be read in " + librariesNamed(formats)
           + ", so whether that name is free cannot be told. Check the stick and try again.";
}

std::string nameWithoutSemicolon(const std::string &title)
{
    // ';' and spaces off the ends of the title first, so a ',' of the
    // title's own stays where it is.
    const QString name = QString::fromStdString(title);
    const auto edge = [](const QChar c) { return c == u';' || c.isSpace(); };
    qsizetype from = 0;
    qsizetype to = name.size();
    while (from < to && edge(name[from])) {
        ++from;
    }
    while (to > from && edge(name[to - 1])) {
        --to;
    }
    // Then each run of ';' inside, with the spaces around it, made ", ".
    QString offered;
    for (qsizetype at = from; at < to;) {
        if (!edge(name[at])) {
            offered += name[at++];
            continue;
        }
        const qsizetype run = at;
        bool semicolon = false;
        while (at < to && edge(name[at])) {
            semicolon = semicolon || name[at] == u';';
            ++at;
        }
        offered += semicolon ? QStringLiteral(", ") : name.mid(run, at - run);
    }
    return offered.toStdString();
}

}  // namespace playlist_export_rules

namespace
{

// The format ids of a whereabouts list, for playlist_export_rules.
std::vector<std::string> formatsOf(const QStringList &libraries)
{
    std::vector<std::string> formats;
    for (const QString &library : libraries) {
        formats.push_back(library.toStdString());
    }
    return formats;
}

using playlist_export_rules::placeUnder;
using playlist_export_rules::underRoot;

namespace fs = std::filesystem;
using infrastructure::longPathSafe;
using Row = PlaylistExportRow;

std::uint64_t sizeOf(const fs::path &file)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(longPathSafe(file), ec);
    return ec ? 0 : static_cast<std::uint64_t>(size);
}

bool sameBytes(const std::string &a, const std::string &b, const application::CancellationToken &cancel)
{
    std::ifstream left(longPathSafe(pathFromUtf8(a)), std::ios::binary);
    std::ifstream right(longPathSafe(pathFromUtf8(b)), std::ios::binary);
    if (!left || !right) {
        return false;
    }
    std::vector<char> one(1 << 16);
    std::vector<char> other(1 << 16);
    while (true) {
        if (cancel.cancelled()) {
            return false;
        }
        left.read(one.data(), static_cast<std::streamsize>(one.size()));
        right.read(other.data(), static_cast<std::streamsize>(other.size()));
        if (left.bad() || right.bad() || left.gcount() != right.gcount()) {
            return false;
        }
        if (!std::equal(one.begin(), one.begin() + left.gcount(), other.begin())) {
            return false;
        }
        if (left.gcount() == 0) {
            return left.eof() && right.eof();
        }
    }
}

// The library path a page gives for a stick: its PIONEER folder, else its
// Engine Library folder.
std::string libraryPathOf(const QString &rekordbox, const QString &engine)
{
    return rekordbox.isEmpty() ? engine.toStdString() : rekordbox.toStdString();
}

// A playlist's titles spelled as one path, the form B's libraries take
// it in (ImportPlaylist, playlistWhereabouts), and the page shows.
std::string spelled(const std::vector<std::string> &titles)
{
    std::string text;
    for (std::size_t i = 0; i < titles.size(); ++i) {
        text += (i == 0 ? "" : "/") + titles[i];
    }
    return text;
}

std::string joined(const std::vector<std::string> &names)
{
    std::string text;
    for (const std::string &name : names) {
        text += (text.empty() ? "" : ", ") + name;
    }
    return text;
}

std::vector<domain::Track> allRows(const application::CatalogTracks &catalogs)
{
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&catalogs.rekordbox, &catalogs.engine, &catalogs.oneLibrary}) {
        if (*catalog) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    return rows;
}

const domain::CatalogRowRef *rowIn(const domain::Track &track, const std::string &format)
{
    for (const domain::CatalogRowRef &row : track.catalogRows) {
        if (row.format == format) {
            return &row;
        }
    }
    return nullptr;
}

// What A has of a track besides its file, for ImportTrackChange.
// EngineMainCueUntouched for the Engine library at `enginePath` (the
// folder holding Database2): a row's cue blobs read under the rule of every
// read of a stick (#342), the answer kept. Each read opens the database and
// closes it again, unless `heldOpen`: then the first read's hold and
// connection are kept for as long as the lookup lives, for a caller that
// asks of every track of the stick at once and takes no other read of it
// meanwhile. Nothing where the library or the row cannot be read.
playlist_export_rules::EngineMainCueUntouched mainCueLookupOf(const QString &enginePath, bool heldOpen = false)
{
    if (enginePath.isEmpty()) {
        return {};
    }
    struct State
    {
        std::string engineLibrary;
        std::map<std::string, std::optional<bool>> known;
        // The database as every read of a stick opens it (#110): a copy
        // where opening the stick's own would leave a write-ahead log
        // beside it, which catalogFilesStamp() would take for a change.
        // The connection after it, so that it closes first.
        std::optional<infrastructure::StickDatabaseRead> read;
        std::unique_ptr<infrastructure::engine::EngineAnalysisRowAccess> rows;
    };
    auto state = std::make_shared<State>();
    state->engineLibrary = enginePath.toStdString();
    return [state, heldOpen](const domain::CatalogRowRef &row) -> std::optional<bool> {
        if (const auto found = state->known.find(row.sourceId); found != state->known.end()) {
            return found->second;
        }
        std::optional<bool> answer;
        try {
            if (!state->rows) {
                state->read.emplace(infrastructure::StickDatabaseRead::engine(state->engineLibrary));
                state->rows = std::make_unique<infrastructure::engine::EngineAnalysisRowAccess>(state->read->pathUtf8());
            }
            std::string error;
            if (const auto blobs = state->rows->readCueBlobs(std::stoll(row.sourceId), &error)) {
                answer = infrastructure::engine::mainCueUntouchedIn(blobs->quickCues);
            }
        } catch (const application::OperationCancelled &) {
            state->rows.reset();
            state->read.reset();
            throw;
        } catch (const std::exception &) {
            answer.reset();
        }
        if (!heldOpen) {
            state->rows.reset();
            state->read.reset();
        }
        state->known.emplace(row.sourceId, answer);
        return answer;
    };
}

// What the libraries of a stick name, its tracks `tracks` (collapsed), its
// root `rootText` (generic): the places of their files and their analysis
// files, for anlzOwner() (#509).
std::shared_ptr<const ListedPlaces> listedPlacesOf(const std::vector<domain::Track> &tracks, const std::string &rootText)
{
    auto listed = std::make_shared<ListedPlaces>();
    for (const domain::Track &track : tracks) {
        if (const std::string place = placeUnder(track.filePath, rootText); !place.empty()) {
            listed->places.insert(application::normalizedPathKey("/" + place));
        }
        // Each analysis file once per track, however many of its rows name it.
        std::set<std::string> analysisFiles;
        if (!track.analysisFile.empty()) {
            analysisFiles.insert(application::normalizedPathKey(track.analysisFile));
        }
        for (const domain::CatalogRowRef &row : track.catalogRows) {
            if (!row.analysisFile.empty()) {
                analysisFiles.insert(application::normalizedPathKey(row.analysisFile));
            }
        }
        for (const std::string &file : analysisFiles) {
            ++listed->analysisFiles[file];
        }
    }
    return listed;
}

StickTrackSource stickSourceOf(const domain::Track &track, const QString &pioneerRoot, const QString &enginePath,
                               const playlist_export_rules::EngineMainCueUntouched &untouched,
                               std::shared_ptr<const ListedPlaces> listed)
{
    StickTrackSource source;
    source.listed = std::move(listed);
    const domain::CatalogRowRef *rekordbox = rowIn(track, "rekordbox");
    const domain::CatalogRowRef *oneLibrary = rowIn(track, "onelibrary");
    const domain::CatalogRowRef *engine = rowIn(track, "engine");
    if (!pioneerRoot.isEmpty()) {
        source.pioneerRoot = pioneerRoot.toStdString();
        if (rekordbox != nullptr && !rekordbox->analysisFile.empty()) {
            source.analysisFile = rekordbox->analysisFile;
        } else if (oneLibrary != nullptr) {
            source.analysisFile = oneLibrary->analysisFile;
        }
    }
    if (engine != nullptr && !enginePath.isEmpty()) {
        try {
            source.engineTrackId = std::stoll(engine->sourceId);
            source.engineLibraryDir = enginePath.toStdString();
        } catch (const std::exception &) {
            source.engineTrackId = -1;
        }
    }
    source.cues = playlist_export_rules::cuesToTake(track, untouched);
    source.cuesFrom = playlist_export_rules::cuesTakenFrom(track, untouched);
    source.engineCuesStayBehind = playlist_export_rules::engineCuesStayBehind(track, untouched);
    source.title = track.title;
    source.artist = track.artist;
    source.album = track.album;
    source.comment = track.comment;
    source.key = track.key;
    source.bpm = track.bpm;
    std::error_code ec;
    if (!track.artworkPath.empty() && fs::is_regular_file(longPathSafe(pathFromUtf8(track.artworkPath)), ec)) {
        source.artworkFile = track.artworkPath;
    }
    return source;
}

// Why A's analysis files of a track cannot go with it to `stickPath`
// ("/Contents/..."), read and tested as the save reads and tests them
// (ImportTrackChange, anlzOwner()): empty when they can, or when there
// are none to take. The save would refuse the track, and with it the
// whole batch, so the row says so now.
std::string analysisRefusal(const StickTrackSource &source, const std::string &stickPath, std::uint64_t audioBytes,
                            double audioSeconds)
{
    if (source.analysisFile.empty()) {
        return {};
    }
    std::string error;
    const auto read = infrastructure::local::readAnlzAnalysisForBackup(
        pathFromUtf8(source.pioneerRoot), infrastructure::local::AnalysisLibraryRekordbox, source.analysisFile,
        audioBytes, &error, true);
    if (!error.empty()) {
        return "its analysis file on this stick cannot be read (" + error + ")";
    }
    if (!read || !read->anlzFiles.contains("DAT")) {
        return {};
    }
    const std::string root = source.stickRoot();
    const AnlzLength length = anlzLength(read->anlzFiles, audioSeconds);
    for (const auto &[extension, bytes] : read->anlzFiles) {
        std::string whyNotTold;
        switch (anlzOwner(bytes, stickPath, root, source.analysisFile, source.listed.get(), length, &whyNotTold)) {
        case AnlzOwner::ThisPlace:
            break;
        case AnlzOwner::FormerPlace:
            // The place the file had before it was found moved (#509): the
            // copy names the place it has now, if it can be written.
            if (!withAnlzPlace(bytes, stickPath)) {
                return "its analysis file (" + extension + ") on this stick names the place its file had before, and "
                       "Seabass cannot write the new one into the copy. Analyse the track again, then export the "
                       "playlist again";
            }
            break;
        case AnlzOwner::CannotTell:
            return "whether its analysis file (" + extension + ") on this stick is its own could not be checked, "
                   "because " + whyNotTold;
        case AnlzOwner::AnotherFile:
            return "its analysis file (" + extension + ") on this stick is of another file than " + stickPath
                   + ". Analyse the track again, then export the playlist again";
        }
    }
    return {};
}

int cueCountOf(const domain::Track &track)
{
    std::size_t most = track.cues.size();
    for (const domain::CatalogRowRef &row : track.catalogRows) {
        most = std::max(most, row.cues.size());
    }
    return static_cast<int>(most);
}

std::string verdictWords(const domain::ImportPlanEntry &entry)
{
    using domain::ImportVerdict;
    switch (entry.verdict) {
    case ImportVerdict::AlreadyOnStick:
        return "its very bytes are on the other stick already, in no library";
    case ImportVerdict::PossibleDuplicate:
    case ImportVerdict::OfferedTwice:
        return "it is the same file as another track of the playlist";
    case ImportVerdict::UnsupportedFormat:
        return "it is not a format every library on the other stick lists";
    case ImportVerdict::Unreadable:
        return "it could not be read as audio";
    case ImportVerdict::TooLargeForFilesystem:
        return "it is larger than one file may be on the other stick";
    case ImportVerdict::DoesNotFit:
        return "it does not fit on the other stick";
    case ImportVerdict::Import:
        break;
    }
    return {};
}

}  // namespace

namespace playlist_export_rules
{

namespace
{

// The row whose cues go with a track, the one choice cuesToTake() and
// cuesTakenFrom() both give. Engine first, then rekordbox, then
// OneLibrary; a row placed at a guess (#433) only where no other has
// cues placed for sure. A row holding nothing but junk (isJunkCue(): the
// main cue Engine's analysis puts on the first beat, a stray press in the
// first second) has no cues a DJ set and is passed by (#465); only where
// no library has any other is the choice made as if junk were cues.
// Engine's main cue is its one memory cue (not a loop); the main cue as its
// analysis set it is passed by wherever it lies, one set by hand is a cue a
// DJ set even in the first second, where `untouched` tells (#465). Asked
// only where the answer turns on it: no other cue of the row is one a DJ
// set.
bool holdsCuesADjSet(const domain::CatalogRowRef &row, const EngineMainCueUntouched &untouched)
{
    const auto isMainCue = [](const domain::CuePoint &cue) {
        return cue.kind == domain::CuePoint::Kind::Memory && !cue.isLoop;
    };
    std::vector<domain::CuePoint> others;
    std::copy_if(row.cues.begin(), row.cues.end(), std::back_inserter(others),
                 [&](const domain::CuePoint &cue) { return !isMainCue(cue); });
    if (!domain::withoutJunkCues(others).empty()) {
        return true;
    }
    const bool engineMainCue = row.format == "engine" && others.size() < row.cues.size();
    const std::optional<bool> mainCueUntouched = engineMainCue && untouched ? untouched(row) : std::nullopt;
    if (!mainCueUntouched) {
        return !domain::withoutJunkCues(row.cues).empty();
    }
    // One set by hand still only where Engine's row writer writes it: a
    // cue it leaves out as junk decides nothing.
    return !*mainCueUntouched && !domain::withoutJunkCues(row.cues).empty();
}

const domain::CatalogRowRef *rowWhoseCuesToTake(const domain::Track &track, const EngineMainCueUntouched &given)
{
    // With no other library's cues to take instead, Engine's are taken
    // either way: its row is not asked.
    const bool othersHaveCues = std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const auto &row) {
        return row.format != "engine" && !row.cues.empty();
    });
    const EngineMainCueUntouched untouched = othersHaveCues ? given : EngineMainCueUntouched{};
    for (const bool junkCounts : {false, true}) {
        const domain::CatalogRowRef *guessed = nullptr;
        for (const char *format : {"engine", "rekordbox", "onelibrary"}) {
            const domain::CatalogRowRef *row = rowIn(track, format);
            if (row == nullptr || row->cues.empty() || (!junkCounts && !holdsCuesADjSet(*row, untouched))) {
                continue;
            }
            if (!domain::anyCueAtAGuess(row->cues)) {
                return row;
            }
            guessed = row;
        }
        if (guessed != nullptr) {
            return guessed;
        }
    }
    return nullptr;
}

}  // namespace

std::vector<domain::CuePoint> cuesToTake(const domain::Track &track, const EngineMainCueUntouched &untouched)
{
    const domain::CatalogRowRef *row = rowWhoseCuesToTake(track, untouched);
    return row != nullptr ? row->cues : std::vector<domain::CuePoint>{};
}

std::string cuesTakenFrom(const domain::Track &track, const EngineMainCueUntouched &untouched)
{
    const domain::CatalogRowRef *row = rowWhoseCuesToTake(track, untouched);
    return row != nullptr ? row->format : std::string();
}

bool engineCuesStayBehind(const domain::Track &track, const EngineMainCueUntouched &untouched)
{
    const domain::CatalogRowRef *engine = rowIn(track, "engine");
    return engine != nullptr && domain::anyCueAtAGuess(domain::withoutJunkCues(engine->cues))
           && holdsCuesADjSet(*engine, untouched) && !domain::anyCueAtAGuess(cuesToTake(track, untouched));
}

std::string namesUnreadWarning(const std::vector<std::string> &titles)
{
    constexpr std::size_t Named = 10;
    std::string names;
    for (std::size_t i = 0; i < titles.size() && i < Named; ++i) {
        names += (i == 0 ? "\"" : ", \"") + titles[i] + "\"";
    }
    if (titles.size() > Named) {
        names += " and " + std::to_string(titles.size() - Named) + " more";
    }
    const std::string remedy = " Export your library from rekordbox again first.";
    if (titles.size() == 1) {
        return "The title, artist, album or key of " + names
               + " could not be read from export.pdb, so it may go to the other stick without them." + remedy;
    }
    return "The title, artist, album or key of " + std::to_string(titles.size())
           + " tracks could not be read from export.pdb (" + names
           + "), so they may go to the other stick without them." + remedy;
}

namespace
{

// "<one> of "Title" could not be read ..., so it may go ... without
// <without>", or for many tracks "<many> of N tracks ... (names), so they
// may go ... without them" (#508).
std::string unreadWarning(const std::vector<std::string> &titles, const std::string &one, const std::string &many,
                          const std::string &without)
{
    constexpr std::size_t Named = 10;
    std::string names;
    for (std::size_t i = 0; i < titles.size() && i < Named; ++i) {
        names += (i == 0 ? "\"" : ", \"") + titles[i] + "\"";
    }
    if (titles.size() > Named) {
        names += " and " + std::to_string(titles.size() - Named) + " more";
    }
    const std::string remedy = " Export your library from rekordbox again first.";
    if (titles.size() == 1) {
        return one + " of " + names + " could not be read from export.pdb, so it may go to the other stick without "
               + without + "." + remedy;
    }
    return many + " of " + std::to_string(titles.size()) + " tracks could not be read from export.pdb (" + names
           + "), so they may go to the other stick without them." + remedy;
}

}  // namespace

std::string cuesUnreadWarning(const std::vector<std::string> &titles)
{
    return unreadWarning(titles, "The cue points", "The cue points", "them");
}

std::string artworkUnreadWarning(const std::vector<std::string> &titles)
{
    return unreadWarning(titles, "The cover", "The covers", "one");
}

std::string commentUnreadWarning(const std::vector<std::string> &titles)
{
    return unreadWarning(titles, "The comment", "The comments", "one");
}

std::string engineCuesStayBehindWarning(const std::vector<std::string> &titles)
{
    constexpr std::size_t Named = 10;
    std::string names;
    for (std::size_t i = 0; i < titles.size() && i < Named; ++i) {
        names += (i == 0 ? "\"" : ", \"") + titles[i] + "\"";
    }
    if (titles.size() > Named) {
        names += " and " + std::to_string(titles.size() - Named) + " more";
    }
    if (titles.size() == 1) {
        return "Any hot cues and loops that only Engine DJ has for " + names
               + " stay behind: the sample rate of its file could not be read, so where they belong is not known. The cue "
                 "points of its other library go along. To take Engine DJ's instead, load the track once on a player or in "
                 "Engine DJ, then export the playlist again.";
    }
    return "Any hot cues and loops that only Engine DJ has for " + std::to_string(titles.size())
           + " tracks stay behind: the sample rate of their files could not be read, so where they belong is not known. The "
             "cue points of their other library go along. To take Engine DJ's instead, load the tracks once on a player or "
             "in Engine DJ, then export the playlist again. The tracks are: "
           + names + ".";
}

Difference differenceOf(const domain::Track &a, const domain::Track &b)
{
    Difference difference;
    std::vector<std::string> what;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        const domain::CatalogRowRef *left = rowIn(a, format);
        const domain::CatalogRowRef *right = rowIn(b, format);
        if (left == nullptr || right == nullptr) {
            continue;
        }
        if (!difference.cues && !domain::sameCuesForSync(left->cues, right->cues, domain::CueFallbackToleranceMs)) {
            difference.cues = true;
            difference.cuesOnA = static_cast<int>(left->cues.size());
            difference.cuesOnB = static_cast<int>(right->cues.size());
            if (!difference.tempo) {
                difference.bpmOnA = left->bpm;
                difference.bpmOnB = right->bpm;
            }
            what.push_back("the cues differ in " + domain::catalogDisplayName(format)
                           + (left->cues.size() == right->cues.size() ? " (as many, but not the same ones)" : ""));
        }
        if (!difference.tempo && std::abs(left->bpm - right->bpm) > 0.05) {
            difference.tempo = true;
            difference.bpmOnA = left->bpm;
            difference.bpmOnB = right->bpm;
            if (!difference.cues) {
                difference.cuesOnA = static_cast<int>(left->cues.size());
                difference.cuesOnB = static_cast<int>(right->cues.size());
            }
            what.push_back("the tempo differs in " + domain::catalogDisplayName(format));
        }
    }
    for (const std::string &one : what) {
        difference.text += (difference.text.empty() ? "" : "; ") + one;
    }
    return difference;
}

void askAboutDifference(PlaylistExportRow &row, const Difference &difference)
{
    row.status = PlaylistExportRow::Status::Differs;
    row.reason = difference.text;
    row.sourceCueCount = difference.cuesOnA;
    row.targetCueCount = difference.cuesOnB;
    row.sourceBpm = difference.bpmOnA;
    row.targetBpm = difference.bpmOnB;
}

}  // namespace playlist_export_rules

namespace
{
// Each library file of a stick, write-ahead logs included, by its size
// and modification time, "absent" where there is none: what changes when
// a restore or another program writes them.
std::string catalogFilesStamp(const std::string &libraryPath)
{
    const fs::path pioneer = pathFromUtf8(catalogPathForFormat(libraryPath, "rekordbox")) / "rekordbox";
    const fs::path engine = pathFromUtf8(catalogPathForFormat(libraryPath, "engine")) / "Database2";
    std::string stamp;
    for (const fs::path &file : {pioneer / "export.pdb", pioneer / "exportLibrary.db", pioneer / "exportLibrary.db-wal",
                                 engine / "m.db", engine / "m.db-wal"}) {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(infrastructure::longPathSafe(file), ec);
        if (ec) {
            stamp += pathToUtf8(file.filename()) + " absent\n";
            continue;
        }
        const auto modified = fs::last_write_time(infrastructure::longPathSafe(file), ec);
        stamp += pathToUtf8(file.filename()) + " " + std::to_string(size) + " "
                 + (ec ? std::string("?") : std::to_string(static_cast<long long>(modified.time_since_epoch().count()))) + "\n";
    }
    return stamp;
}

std::map<std::string, infrastructure::UndoFingerprint> databasesNow(const std::string &libraryPath)
{
    std::map<std::string, infrastructure::UndoFingerprint> prints;
    for (const fs::path &file : infrastructure::stickCatalogFiles(catalogPathForFormat(libraryPath, "rekordbox"),
                                                                  catalogPathForFormat(libraryPath, "engine"))) {
        prints.emplace(pathToUtf8(file), infrastructure::undoFingerprintOf(file));
    }
    return prints;
}

// So that the next read of that stick is of its files: an edit may keep a
// file's size and time, or be in a database's log alone. A page reading
// there now finishes its own read, which is not kept.
void forgetWhatWasRead(const std::string &libraryPath)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(pathFromUtf8(libraryPath).parent_path()));
    infrastructure::StickReadSnapshots::instance().forget();
}

// StickTrackSource::analysisStamp of files that could not be read: never
// what a save finds.
constexpr const char *NotStamped = "not read";

std::string analysisStampNow(const std::string &libraryPath, const std::string &analysisFile)
{
    std::string error;
    const auto read = infrastructure::local::readAnlzAnalysisForBackup(
        pathFromUtf8(catalogPathForFormat(libraryPath, "rekordbox")), infrastructure::local::AnalysisLibraryRekordbox,
        analysisFile, 0, &error, true);
    return !error.empty() ? NotStamped : analysisFilesStamp(read ? read->anlzFiles : std::map<std::string, std::string>());
}

// The stick's databases and the analysis files of the playlist's tracks as
// they are, before a cue or a field is read from them: a write since then
// is one the save sees, whether the rows have it or not, and at worst it
// reads the tracks a second time. Which files those are is asked of the
// libraries as last read, cached or not: a file missing here is NotStamped.
void stampBeforeReading(StickSourceMoment &moment, const std::string &libraryPath, const std::string &playlist,
                        const application::CancellationToken &cancel)
{
    moment.databases = databasesNow(libraryPath);
    const StickCatalogRead guess = readAllStickCatalogTracks(libraryPath, cancel);
    cancel.throwIfCancelled();
    for (const domain::Track &track : allRows(guess.catalogs)) {
        if (!track.analysisFile.empty()
            && std::any_of(track.playlists.begin(), track.playlists.end(),
                           [&](const domain::PlaylistMembership &in) { return in.name == playlist; })  // path-ok: with the titles, once read
            && !moment.analysisFiles.contains(track.analysisFile)) {
            cancel.throwIfCancelled();
            moment.analysisFiles.emplace(track.analysisFile, analysisStampNow(libraryPath, track.analysisFile));
        }
    }
}

// Whether the stick is still as `earlier` found it before reading.
bool stillAsRead(const StickSourceMoment &earlier, const std::string &libraryPath, const application::CancellationToken &cancel)
{
    return !earlier.changed()
        && std::all_of(earlier.analysisFiles.begin(), earlier.analysisFiles.end(), [&](const auto &one) {
               cancel.throwIfCancelled();
               return one.second != NotStamped && one.second == analysisStampNow(libraryPath, one.first);
           });
}

// The stick's tracks as they are now. `libraries`: those it had, each to be
// there still.
StickSourceMoment::Tracks tracksNow(const std::string &libraryPath, const std::vector<std::string> &libraries,
                                    const QString &pioneerRoot, const QString &enginePath,
                                    const application::CancellationToken &cancel)
{
    forgetWhatWasRead(libraryPath);
    application::NullProgressReporter quiet;
    const StickCatalogRead read = readAllStickCatalogs(libraryPath, quiet, cancel);
    cancel.throwIfCancelled();
    std::vector<std::string> missing = read.failed;
    const std::vector<std::string> present = read.catalogs.present();
    for (const std::string &format : libraries) {
        if (std::find(present.begin(), present.end(), format) == present.end()
            && std::find(missing.begin(), missing.end(), format) == missing.end()) {
            missing.push_back(format);
        }
    }
    StickSourceMoment::Tracks tracks;
    if (!missing.empty()) {
        for (std::string &format : missing) {
            format = domain::catalogDisplayName(format);
        }
        tracks.error = "its library in " + joined(missing);
        return tracks;
    }
    const auto untouched = mainCueLookupOf(enginePath, true);
    const std::vector<domain::Track> all = application::collapseCatalogRows(allRows(read.catalogs));
    const auto listed = listedPlacesOf(all, pathToGenericUtf8(pathFromUtf8(libraryPath).parent_path()));
    for (const domain::Track &track : all) {
        cancel.throwIfCancelled();
        tracks.byFile[application::normalizedPathKey(track.filePath)].emplace_back(
            track.filePath, stickSourceOf(track, pioneerRoot, enginePath, untouched, listed));
    }
    return tracks;
}
}  // namespace

PreparedPlaylistExport preparePlaylistExport(const PlaylistExportRequest &request,
                                             const application::CancellationToken &cancel)
{
    PreparedPlaylistExport prepared;
    const std::string sourceLibrary = libraryPathOf(request.sourceRekordboxPath, request.sourceEnginePath);
    const std::string targetLibrary = libraryPathOf(request.targetRekordboxPath, request.targetEnginePath);
    if (sourceLibrary.empty() || targetLibrary.empty()) {
        prepared.refusal = "Both sticks are needed to export a playlist.";
        return prepared;
    }
    const fs::path sourceRoot = pathFromUtf8(sourceLibrary).parent_path();
    const fs::path targetRoot = pathFromUtf8(targetLibrary).parent_path();
    const std::string sourceRootText = pathToGenericUtf8(sourceRoot);
    const std::string targetRootText = pathToGenericUtf8(targetRoot);
    if (application::normalizedPathKey(sourceRootText) == application::normalizedPathKey(targetRootText)) {
        prepared.refusal = "The playlist is on this stick already. Choose another stick to export it to.";
        return prepared;
    }

    // Both sticks, every library. Nothing of A is written.
    //
    // A's library files as they are before they are read: the same again
    // once each copied track's file is noted (ImportTrackChange::
    // setStickSource), or a restore of A, or another program, wrote them
    // in between and the fields read may not belong to the files noted
    // (#342).
    // And by content, for the save, which may come much later (#371): first
    // the stamps, then the caches let go, then the read, so that no row is
    // older than its stamp.
    const auto moment = std::make_shared<StickSourceMoment>();
    prepared.moment = moment;
    const std::string sourceCatalogsBefore = catalogFilesStamp(sourceLibrary);
    if (request.earlier && stillAsRead(*request.earlier, sourceLibrary, cancel)) {
        moment->databases = request.earlier->databases;
        moment->analysisFiles = request.earlier->analysisFiles;
    } else {
        stampBeforeReading(*moment, sourceLibrary, request.playlist, cancel);
        forgetWhatWasRead(sourceLibrary);
    }
    application::NullProgressReporter quiet;
    const StickCatalogRead source = readAllStickCatalogs(sourceLibrary, quiet, cancel);
    cancel.throwIfCancelled();
    if (request.afterSourceReadForTesting) {
        request.afterSourceReadForTesting();
    }
    if (!source.failed.empty()) {
        prepared.refusal = "This stick has a library that could not be read (" + joined(source.failed)
                           + "), so its playlist cannot be exported with any confidence.";
        return prepared;
    }
    const StickCatalogRead target = readAllStickCatalogs(targetLibrary, quiet, cancel);
    cancel.throwIfCancelled();
    if (!target.failed.empty()) {
        prepared.refusal = "The other stick has a library that could not be read (" + joined(target.failed)
                           + "). A track belongs in every library of a stick, so nothing is exported.";
        return prepared;
    }
    const std::vector<std::string> present = target.catalogs.present();
    if (present.empty()) {
        prepared.refusal = "The other stick has no library to export the playlist into.";
        return prepared;
    }

    // The playlist on A: the node Browse lists under request.playlist,
    // found in each library by that whole name (never cut at a "/"), and
    // from here on known by its titles (#324). A library with two
    // playlists of that name cannot say which one is meant; one whose
    // playlist has other titles (a "/" inside a title) holds another one.
    std::vector<std::pair<std::string, std::vector<PlaylistPathsRead::Node>>> nodesBy;
    for (const std::string &format : source.catalogs.present()) {
        PlaylistPathsRead read = playlistPathsIn(format, catalogPathForFormat(sourceLibrary, format));
        if (!read.error.empty()) {
            prepared.refusal = "This stick's playlists could not be read in " + domain::catalogDisplayName(format)
                               + " (" + read.error + "), so its playlist cannot be exported with any confidence.";
            return prepared;
        }
        nodesBy.emplace_back(format, std::move(read.nodes));
    }
    const playlist_export_rules::FoundPlaylist found =
        playlist_export_rules::findPlaylist(nodesBy, request.playlist, request.sourceFormat);
    if (!found.refusal.empty()) {
        prepared.refusal = found.refusal;
        return prepared;
    }
    if (found.titles.empty()) {
        prepared.refusal = "The playlist \"" + request.playlist + "\" holds no track on this stick.";
        return prepared;
    }
    prepared.playlistTitles = found.titles;
    const std::set<std::string> &holding = found.holding;
    const std::string foundPath = domain::playlistPathListedAs(request.playlist, found.titles);
    for (const std::string &format : found.otherTitles) {
        prepared.warnings.push_back(domain::catalogDisplayName(format) + " has a different playlist that also reads \""
                                    + request.playlist
                                    + "\", because a name in its path holds a \"/\". The export leaves that one out.");
    }
    for (const std::string &format : found.unclear) {
        prepared.warnings.push_back(domain::catalogDisplayName(format) + " has two playlists listed as \"" + request.playlist
                                    + "\", so it was not compared. The export follows "
                                    + domain::catalogDisplayName(request.sourceFormat) + ".");
    }

    // The playlist on A in its order: from the library it was picked in.
    // Where A's libraries hold other entries in it, the overview says so.
    // A membership is of this node by the library's own id of it, not by
    // the name, which a playlist of other titles can read as too (a
    // "/" inside a title); a reader that knows no id leaves the name to
    // decide.
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> sourceLibraries[] = {
        {"rekordbox", &source.catalogs.rekordbox}, {"onelibrary", &source.catalogs.oneLibrary}, {"engine", &source.catalogs.engine}};
    std::vector<std::pair<std::string, std::vector<std::pair<int, std::string>>>> entriesBy;
    for (const auto &[format, catalog] : sourceLibraries) {
        if (!*catalog
            || std::find(found.otherTitles.begin(), found.otherTitles.end(), format) != found.otherTitles.end()
            || std::find(found.unclear.begin(), found.unclear.end(), format) != found.unclear.end()) {
            continue;
        }
        std::vector<std::pair<int, std::string>> entries;
        if (holding.count(format)) {
            for (const domain::Track &row : **catalog) {
                for (const domain::PlaylistMembership &membership : row.playlists) {
                    const bool ofThisNode = membership.playlistId != 0
                                                ? membership.playlistId == found.ids.at(format)
                                                : membership.titles.empty() ? membership.name == foundPath  // path-ok: no titles known
                                                                            : membership.titles == found.titles;
                    if (ofThisNode) {
                        entries.emplace_back(membership.position, row.filePath);
                    }
                }
            }
        }
        playlist_export_rules::sortEntries(entries);
        entriesBy.emplace_back(format, std::move(entries));
    }
    std::vector<std::pair<int, std::string>> ordered;
    std::string usedLibrary;
    for (const auto &[format, entries] : entriesBy) {
        if (!entries.empty() && (request.sourceFormat.empty() || format == request.sourceFormat)) {
            ordered = entries;
            usedLibrary = format;
            break;
        }
    }
    if (!ordered.empty()) {
        std::vector<std::pair<std::string, std::vector<std::string>>> filesBy;
        for (const auto &[format, entries] : entriesBy) {
            std::vector<std::string> files;
            for (const auto &entry : entries) {
                files.push_back(entry.second);
            }
            filesBy.emplace_back(format, std::move(files));
        }
        if (std::string warning = playlist_export_rules::libraryDisagreement(filesBy, usedLibrary); !warning.empty()) {
            prepared.warnings.push_back(std::move(warning));
        }
    }
    if (ordered.empty()) {
        // Where its tracks are, if anywhere.
        std::string elsewhere;
        for (const auto &[format, entries] : entriesBy) {
            if (!entries.empty()) {
                elsewhere += (elsewhere.empty() ? "" : ", ") + domain::catalogDisplayName(format) + " "
                             + std::to_string(entries.size());
            }
        }
        prepared.refusal = "The playlist \"" + request.playlist + "\" holds no track "
                           + (request.sourceFormat.empty() ? std::string("on this stick")
                                                           : "in " + domain::catalogDisplayName(request.sourceFormat))
                           + (elsewhere.empty() ? std::string(", so there is nothing to export.")
                                                : ". Other libraries have its tracks (" + elsewhere
                                                      + "): switch to one of them and export it from there.");
        return prepared;
    }

    const std::vector<domain::Track> sourceTracks = application::collapseCatalogRows(allRows(source.catalogs));
    const std::shared_ptr<const ListedPlaces> listedOnSource = listedPlacesOf(sourceTracks, sourceRootText);
    const std::vector<domain::Track> targetTracks = application::collapseCatalogRows(allRows(target.catalogs));
    // Two files can share a path key (#432), so a key holds each of its own.
    std::map<std::string, std::vector<std::size_t>> sourceByKey;
    for (std::size_t i = 0; i < sourceTracks.size(); ++i) {
        sourceByKey[application::normalizedPathKey(sourceTracks[i].filePath)].push_back(i);
    }
    // One entry per track, a repeat left out: a playlist holds a track
    // once on B as every import puts it there.
    std::vector<domain::Track> inPlaylist;
    std::set<std::size_t> seen;
    for (const auto &[position, file] : ordered) {
        const auto found = sourceByKey.find(application::normalizedPathKey(file));
        if (found == sourceByKey.end()) {
            continue;
        }
        std::vector<std::string> spellings;
        for (const std::size_t i : found->second) {
            spellings.push_back(sourceTracks[i].filePath);
        }
        const auto named = application::spellingNamed(spellings, file);
        if (named && seen.insert(found->second[*named]).second) {
            inPlaylist.push_back(sourceTracks[found->second[*named]]);
        }
    }

    const auto pathKey = [](const std::string &path) { return application::normalizedPathKey(path); };
    // B's files by key: more than one where their names differ only in
    // letter case or accent form (#435), which only such a key asks the
    // stick about.
    std::map<std::string, std::vector<std::size_t>> targetByKey;
    bool targetSpellsTwice = false;
    for (std::size_t i = 0; i < targetTracks.size(); ++i) {
        if (!targetTracks[i].filePath.empty()) {
            auto &files = targetByKey[pathKey(targetTracks[i].filePath)];
            files.push_back(i);
            targetSpellsTwice = targetSpellsTwice || files.size() > 1;
        }
    }
    // Which of B's files `atKey` (sharing one key) the path `spelled` on B
    // is: the one spelled alike, else the only one B's folders say it is.
    // Never one whose rows the scan could not tell from another file's.
    // Asked of each file, the folders answer for the two names alone: a
    // third spelling that folds to both of a pair on a disk ignoring case
    // reads as each of them, so two such answers are no answer.
    infrastructure::paths::FolderNames targetFolders;
    // A row whose file is gone names no file, and is not asked about.
    // One this Mac lists and cannot open is there (#477).
    const auto gone = [](const std::string &file) {
        try {
            return infrastructure::lookAt(pathFromUtf8(file)).notThere() && !infrastructure::nameTroubleAt(file);
        } catch (const std::exception &) {
            return false;
        }
    };
    const auto targetNamed = [&](const std::vector<std::size_t> &files,
                                 const std::string &spelled) -> std::optional<std::size_t> {
        std::vector<std::size_t> atKey;
        for (const std::size_t i : files) {
            if (!gone(targetTracks[i].filePath)) {
                atKey.push_back(i);
            }
        }
        for (const std::size_t i : atKey) {
            if (targetTracks[i].spellingUnsure) {
                return std::nullopt;
            }
        }
        for (const std::size_t i : atKey) {
            if (infrastructure::paths::spelledAlike(targetTracks[i].filePath, spelled)) {
                return i;
            }
        }
        std::optional<std::size_t> said;
        for (const std::size_t i : atKey) {
            if (infrastructure::paths::sameFileOnStick(targetTracks[i].filePath, spelled, targetFolders)
                == std::optional<bool>(true)) {
                if (said) {
                    return std::nullopt;
                }
                said = i;
            }
        }
        return said;
    };
    domain::PlaceSpellings spellings;
    spellings.alike = [&](const domain::Track &onA, const domain::Track &onB) {
        const std::string place = placeUnder(onA.filePath, sourceRootText);
        return !place.empty() && place == placeUnder(onB.filePath, targetRootText);
    };
    spellings.pick = [&](const domain::Track &onA, const std::vector<std::size_t> &atPlace) -> std::optional<std::size_t> {
        const std::string place = placeUnder(onA.filePath, sourceRootText);
        if (place.empty()) {
            return std::nullopt;
        }
        return targetNamed(atPlace, underRoot(targetRootText, place));
    };
    spellings.gone = [&](const domain::Track &onB) { return gone(onB.filePath); };
    // A's other files of a track's key: where it has any, B's one file
    // there is this track's only when spelled like it.
    spellings.siblings = [&](const domain::Track &onA) {
        std::vector<const domain::Track *> others;
        if (const auto atKey = sourceByKey.find(application::normalizedPathKey(onA.filePath)); atKey != sourceByKey.end()) {
            for (const std::size_t i : atKey->second) {
                if (sourceTracks[i].filePath != onA.filePath) {
                    others.push_back(&sourceTracks[i]);
                }
            }
        }
        return others;
    };

    // The playlist on B.
    QString targetPioneer;
    QString targetEngine;
    QStringList libraries;
    std::set<std::string> formats;
    for (const std::string &format : present) {
        formats.insert(format);
        libraries << QString::fromStdString(format);
        const QString path = QString::fromStdString(catalogPathForFormat(targetLibrary, format));
        (format == "engine" ? targetEngine : targetPioneer) = path;
    }
    // A's titles, folders and all, each as it is: a title may hold a "/"
    // ("AC/DC"), and B's playlist and folders are found and made by the
    // titles, never by cutting a spelled path (#347).
    prepared.targetTitles = prepared.playlistTitles;
    prepared.suggestedName = prepared.playlistTitles.back();
    // A folder B has of the same name with its accents stored another way
    // is that folder (#512): the playlist goes into it, by B's spelling,
    // not into a second one made beside it. Spelled more than one way on
    // B, which one is meant is not known. One differing only in capitals
    // is another folder: made, and said.
    std::string folderCapitals;
    if (prepared.targetTitles.size() > 1) {
        std::vector<std::pair<std::string, PlaylistPathsRead>> reads;
        for (const std::string &format : present) {
            reads.emplace_back(format, playlistPathsIn(format, catalogPathForFormat(targetLibrary, format)));
        }
        for (std::size_t level = 0; level + 1 < prepared.targetTitles.size() && !prepared.nameNeeded; ++level) {
            std::set<std::string> otherSpellings;
            bool exact = false;
            PlaylistWhereabouts capitals;
            for (const auto &[format, read] : reads) {
                for (const PlaylistPathsRead::Node &node : read.nodes) {  // unreadable: said below
                    if (node.titles.size() != level + 1
                        || !std::equal(node.titles.begin(), node.titles.end() - 1, prepared.targetTitles.begin())) {
                        continue;
                    }
                    const std::string &title = node.titles.back();
                    const application::PlaylistNameMatch match =
                        application::comparePlaylistNames(title, prepared.targetTitles[level]);
                    if (match == application::PlaylistNameMatch::Same) {
                        if (title == prepared.targetTitles[level]) {
                            exact = true;
                        } else {
                            otherSpellings.insert(title);
                        }
                    } else if (match == application::PlaylistNameMatch::SameButCapitals) {
                        capitals.lookAlikes.push_back(
                            {QString::fromStdString(format), node.path, node.titles, true, node.folder});
                    }
                }
            }
            const std::vector<std::string> folder(prepared.targetTitles.begin(),
                                                  prepared.targetTitles.begin() + static_cast<std::ptrdiff_t>(level + 1));
            if (otherSpellings.empty()) {
                if (!exact && folderCapitals.empty()) {
                    folderCapitals = capitalsOnlyWords(
                        capitals,
                        "The export makes the folder \"" + spelled(folder)
                            + "\" beside it. If you meant that one, rename one of the two in Browse so they match, "
                              "then export again.",
                        {}, "The other stick already has");
                }
            } else if (otherSpellings.size() == 1 && !exact) {
                prepared.targetTitles[level] = *otherSpellings.begin();
            } else {
                prepared.nameNeeded = true;
                prepared.nameNeededWhy = "The other stick has the folder \"" + spelled(folder)
                                         + "\" with its accents stored more than one way, so the playlist cannot go "
                                           "into one of them. Give it a new name there, at the top level, or rename "
                                           "the folder in Browse on that stick so that every library spells it "
                                           "alike, then export again.";
            }
        }
    }
    PlaylistTitlesWhereabouts where = playlistWhereaboutsByTitles(targetPioneer, targetEngine, prepared.targetTitles);
    // B's playlist of the same name with its accents stored another way
    // is the playlist of that name (#512): asked about as one of the same
    // spelling is, and found by B's own spelling. Spelled more than one way
    // on B, which one is meant is not known.
    std::set<std::vector<std::string>> sameSpellings;
    for (const PlaylistWhereabouts::LookAlike &alike : where.lookAlikes) {
        if (!alike.capitalsOnly) {
            sameSpellings.insert(alike.titles);
        }
    }
    bool spelledTwoWays = false;
    if (!sameSpellings.empty() && where.unreadable.isEmpty() && !prepared.nameNeeded) {
        if (sameSpellings.size() == 1 && where.having.isEmpty()) {
            prepared.targetTitles = *sameSpellings.begin();
            where = playlistWhereaboutsByTitles(targetPioneer, targetEngine, prepared.targetTitles);
        } else {
            spelledTwoWays = true;
            prepared.nameNeeded = true;
            prepared.nameNeededWhy = sameNameWords(where,
                                                   "It is spelled more than one way there, so the tracks cannot go "
                                                   "into one of them. Give it a new name there.",
                                                   {}, "The other stick already has");
        }
    }
    prepared.targetPlaylist = spelled(prepared.targetTitles);
    // The folders it goes into: where B has a node of such a path, it
    // must be a folder in each library holding it (the save makes the
    // ones B lacks). A playlist there asks for a new name.
    if (where.having.isEmpty() && where.unreadable.isEmpty() && !spelledTwoWays && prepared.targetTitles.size() > 1) {
        for (const std::string &format : present) {
            const PlaylistPathsRead read = playlistPathsIn(format, catalogPathForFormat(targetLibrary, format));
            if (!read.error.empty()) {
                where.unreadable << QString::fromStdString(format);
                continue;
            }
            // How many nodes B has of each folder's titles: two of one
            // (one name twice in a folder) leave the save no folder to
            // pick, and it would refuse.
            std::vector<int> nodesOfFolder(prepared.targetTitles.size() - 1, 0);
            for (const PlaylistPathsRead::Node &node : read.nodes) {
                const bool inPath = !node.titles.empty() && node.titles.size() < prepared.targetTitles.size()
                                    && std::equal(node.titles.begin(), node.titles.end(), prepared.targetTitles.begin());
                if (!inPath) {
                    continue;
                }
                ++nodesOfFolder[node.titles.size() - 1];
                if (!node.folder && !prepared.nameNeeded) {
                    prepared.nameNeeded = true;
                    prepared.nameNeededWhy = "The other stick has a playlist \"" + spelled(node.titles)
                                             + "\" where a folder of it would go. Give it a new name there.";
                }
            }
            for (std::size_t i = 0; i < nodesOfFolder.size() && !prepared.nameNeeded; ++i) {
                if (nodesOfFolder[i] > 1) {
                    const std::vector<std::string> folder(prepared.targetTitles.begin(),
                                                          prepared.targetTitles.begin() + static_cast<std::ptrdiff_t>(i + 1));
                    prepared.nameNeeded = true;
                    prepared.nameNeededWhy = "The other stick has \"" + spelled(folder)
                                             + "\" more than once where a folder of it would go. Give it a new name "
                                               "there.";
                }
            }
        }
    }
    // Engine takes no ';' in a title (it joins titles with one), so with
    // an Engine library on B a title holding one asks for a new name.
    const auto engineRefuses = [&formats](const std::vector<std::string> &titles) {
        return formats.count("engine") > 0 && std::any_of(titles.begin(), titles.end(), [](const std::string &title) {
                   return title.find(';') != std::string::npos;
               });
    };
    if (where.unreadable.isEmpty() && !prepared.nameNeeded && engineRefuses(prepared.targetTitles)) {
        prepared.nameNeeded = true;
        prepared.nameNeededWhy = "Engine takes no \";\" in a playlist or folder name, and the other stick has an Engine "
                                 "library. Give it a new name there.";
    }
    // With an Engine library on B the name offered is the title with each
    // ";" made ", ", whichever question asks for a new name, so taking it
    // as it is never meets the ";" refusal.
    if (formats.count("engine") > 0) {
        prepared.suggestedName = playlist_export_rules::nameWithoutSemicolon(prepared.playlistTitles.back());
    }
    if (!where.unreadable.isEmpty()) {
        prepared.refusal = "The other stick's playlists could not be read in "
                           + playlist_export_rules::librariesNamed(formatsOf(where.unreadable))
                           + ", so nothing is exported. Check the stick and try again.";
        return prepared;
    }
    prepared.playlistExists = !where.having.isEmpty();
    // A playlist B has already may hold a track this cannot place: adding
    // it there by hand would make it twice. Not so for a new name.
    const std::string advice = prepared.playlistExists
                                       && request.choices.existing != PlaylistExportChoices::Existing::NewName
                                   ? " That playlist on the other stick may hold it already: look there in "
                                         + std::string(domain::product_names::kRekordbox) + " or "
                                         + std::string(domain::product_names::kEngineDj) + "."
                                   : domain::PlaceSpellings::defaultAdvice();
    spellings.advice = advice;
    const std::vector<domain::StickTrackMatch> matches = domain::matchTracksAcrossSticks(
        inPlaylist, sourceRootText, targetTracks, targetRootText, pathKey, nullptr, spellings);
    cancel.throwIfCancelled();
    std::optional<ImportPlaylist> playlist;
    bool playlistAnswered = true;
    if (!prepared.playlistExists && !prepared.nameNeeded) {
        // Inside A's folders, each one B lacks made with it.
        playlist = ImportPlaylist{prepared.targetPlaylist, true, std::nullopt, false, prepared.targetTitles};
    } else {
        switch (request.choices.existing) {
        case PlaylistExportChoices::Existing::Ask:
            playlistAnswered = false;
            break;
        case PlaylistExportChoices::Existing::AddMissing: {
            // Nothing on B to add to: only a new name answers.
            if (prepared.nameNeeded) {
                playlistAnswered = false;
                break;
            }
            // A track's membership names its playlist by the spelled path,
            // so where another node reads as the same, what B's playlist
            // holds already cannot be told.
            QStringList unclear;
            for (const QString &library : where.having) {
                if (where.spellingShared.contains(library)) {
                    unclear << library;
                }
            }
            if (!unclear.isEmpty()) {
                prepared.refusal = "The other stick has another playlist or folder that also reads \""
                                   + prepared.targetPlaylist + "\" in "
                                   + unclear.join(QStringLiteral(", ")).toStdString()
                                   + ", so which tracks its playlist holds already cannot be told. Export it under "
                                     "another name.";
                return prepared;
            }
            ImportPlaylist into{prepared.targetPlaylist, false, std::nullopt, false, prepared.targetTitles};
            if (where.having.size() < where.onStick.size()) {
                if (prepared.targetTitles.size() > 1) {
                    prepared.refusal = "The other stick has \"" + prepared.targetPlaylist + "\" in "
                                       + where.having.join(QStringLiteral(", ")).toStdString()
                                       + " only, inside a folder, so the tracks cannot be added to it in every "
                                         "library. Export it under another name.";
                    return prepared;
                }
                into.createWhereMissing = true;
            }
            playlist = into;
            break;
        }
        case PlaylistExportChoices::Existing::NewName: {
            const std::string &name = request.choices.newName;
            // One title, at the top level; a "/" in it is part of the
            // name, as in any title.
            if (name.empty()) {
                playlistAnswered = false;
                break;
            }
            if (engineRefuses({name})) {
                prepared.newNameRefused = productName(domain::product_names::kEngineDj).toStdString()
                                          + " takes no \";\" in a name. Pick a name without one.";
                playlistAnswered = false;
                break;
            }
            const PlaylistTitlesWhereabouts named = playlistWhereaboutsByTitles(targetPioneer, targetEngine, {name});
            if (!named.having.isEmpty()) {
                prepared.newNameRefused = "The other stick already has a playlist or folder of that name. Pick another.";
                playlistAnswered = false;
                break;
            }
            if (const std::string same = sameNameWords(named, "Pick another.", {}, "The other stick already has");
                !same.empty()) {
                prepared.newNameRefused = same;
                playlistAnswered = false;
                break;
            }
            if (!named.unreadable.isEmpty()) {
                // B was read a moment ago for the export's own name, and
                // an unreadable B is refused right after that read, so
                // the only way here is a stick gone or failing in between.
                prepared.newNameRefused = playlist_export_rules::newNameUnreadable(formatsOf(named.unreadable));
                playlistAnswered = false;
                break;
            }
            prepared.targetTitles = {name};
            prepared.targetPlaylist = name;
            where = named;
            playlist = ImportPlaylist{name, true, std::nullopt, false, {name}};
            break;
        }
        }
    }
    if (!playlistAnswered) {
        ++prepared.openQuestions;
    }
    // A playlist made new beside another node that reads the same: the
    // save makes it (it finds each by its titles), yet Browse lists the
    // two under one name until one is renamed.
    if (playlist && (playlist->create || playlist->createWhereMissing) && !where.spellingShared.isEmpty()) {
        prepared.warnings.push_back("The other stick already has a playlist or folder that reads \""
                                    + prepared.targetPlaylist
                                    + "\". Browse lists both under that name until one is renamed.");
    }
    // One there that differs only in capitals (#512): a second playlist is
    // made all the same, and the person told.
    if (playlist && playlist->create) {
        if (const std::string capitals = capitalsOnlyWords(
                where, "The export makes \"" + prepared.targetPlaylist
                           + "\" beside it. If you meant that one, rename one of the two in Browse so they match, "
                             "then export again.",
                {}, "The other stick already has");
            !capitals.empty()) {
            prepared.warnings.push_back(capitals);
        }
    }
    if (playlist && (playlist->create || playlist->createWhereMissing) && !folderCapitals.empty()) {
        prepared.warnings.push_back(folderCapitals);
    }

    // The rows, and the files to copy.
    std::vector<std::string> toCopy;
    std::set<std::string> copyAnyway;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const domain::StickTrackMatch &match = matches[i];
        const domain::Track &track = inPlaylist[match.source];
        Row row;
        row.sourceFile = track.filePath;
        row.title = track.title;
        row.artist = track.artist;
        row.reason = match.reason;
        row.bytes = track.fileSizeBytes;
        row.sourceCueCount = cueCountOf(track);
        row.sourceBpm = track.bpm;
        if (const auto *same = match.same()) {
            const domain::Track &onB = targetTracks[same->target];
            row.targetFile = onB.filePath;
            row.targetCueCount = cueCountOf(onB);
            row.targetBpm = onB.bpm;
            const auto difference = playlist_export_rules::differenceOf(track, onB);
            if (difference.text.empty()) {
                row.status = Row::Status::OnTarget;
            } else {
                playlist_export_rules::askAboutDifference(row, difference);
                const auto chosen = request.choices.differing.find(track.filePath);
                if (chosen != request.choices.differing.end()) {
                    row.answered = true;
                    row.choice = chosen->second ? "keep" : "leave";
                }
            }
        } else if (match.kind == domain::StickTrackMatch::Kind::CannotTell) {
            // Neither copied nor asked about: which file it is cannot be
            // told, and its place on B is taken (#435).
            row.status = Row::Status::LeftOut;
        } else if (match.kind == domain::StickTrackMatch::Kind::Missing) {
            row.status = Row::Status::Copy;
            toCopy.push_back(track.filePath);
            // The matching compared titles only with a length known from
            // A's libraries; without one, the import's own look at B's
            // songs (with the file's length) still asks, unless the copy
            // was asked for.
            const auto chosen = request.choices.unsure.find(track.filePath);
            if (playlist_export_rules::importAnyway(
                    track.durationSeconds, chosen != request.choices.unsure.end() ? &chosen->second : nullptr)) {
                copyAnyway.insert(track.filePath);
            }
        } else {
            row.status = Row::Status::Unsure;
            for (const auto &candidate : match.candidates) {
                row.candidates.emplace_back(targetTracks[candidate.target].filePath, candidate.reason);
            }
            const auto chosen = request.choices.unsure.find(track.filePath);
            if (chosen != request.choices.unsure.end()) {
                const bool known = chosen->second.empty() || (chosen->second == "copy" && track.streamingSource.empty())
                                   || std::any_of(row.candidates.begin(), row.candidates.end(),
                                                  [&](const auto &one) { return one.first == chosen->second; });
                if (known) {
                    row.answered = true;
                    row.choice = chosen->second;
                    if (row.choice == "copy") {
                        toCopy.push_back(track.filePath);
                        copyAnyway.insert(track.filePath);
                    } else if (!row.choice.empty()) {
                        row.targetFile = row.choice;
                    }
                }
            }
        }
        if ((row.status == Row::Status::Unsure || row.status == Row::Status::Differs) && !row.answered) {
            ++prepared.openQuestions;
        }
        prepared.rows.push_back(std::move(row));
    }

    // The copies planned as an import onto B: what fits, what B's
    // libraries take, what B has the very bytes of already.
    domain::ImportStick stick;
    stick.root = targetRootText;
    stick.libraryTracks = allRows(target.catalogs);
    const auto walk =
        request.walk ? request.walk(targetRootText, cancel)
                     : infrastructure::cleanup::walkAudioFiles(targetRootText, cancel,
                                                               infrastructure::cleanup::LinkedRoot::Follow);
    for (const auto &file : walk.files) {
        stick.files.push_back({file.filePath, file.fileSizeBytes});
    }
    cancel.throwIfCancelled();
    if (walk.incomplete) {
        // As Clean Up says of its own walk: what was not seen is not
        // claimed. A file in a folder that could not be read is neither
        // found as the same bytes nor as a place taken; a copy is never
        // written over a file all the same.
        prepared.warnings.push_back("Part of the other stick could not be read, so a track it has in a folder that "
                                    "could not be read may be copied a second time.");
    }
    const QStorageInfo storage(pathToQString(targetRoot));
    stick.freeBytes = storage.isValid() && storage.bytesAvailable() > 0 ? static_cast<std::uint64_t>(storage.bytesAvailable()) : 0;
    stick.clusterBytes = storage.isValid() && storage.blockSize() > 0 ? static_cast<std::uint64_t>(storage.blockSize()) : 0;
    stick.maxFileBytes = domain::maxFileBytesFor(QString::fromLatin1(storage.fileSystemType()).toLower().toStdString());
    // As for an import: what the save asks for once the files are copied.
    std::vector<BackupTarget> savedFiles;
    if (!targetPioneer.isEmpty()) {
        const std::string pioneer = targetPioneer.toStdString();
        savedFiles.push_back({pathToUtf8(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb"), {}});
        savedFiles.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), {}});
    }
    if (!targetEngine.isEmpty()) {
        savedFiles.push_back({pathToUtf8(pathFromUtf8(targetEngine.toStdString()) / "Database2" / "m.db"), {}});
    }
    stick.reserveBytes = SaveContext::roomToSave(savedFiles) + 32ull * 1024 * 1024;
    stick.sideWrites = domain::importSideWrites(formats, true, true);
    stick.acceptedExtensions = domain::importableExtensions(formats);
    prepared.freeBytes = stick.freeBytes;

#ifdef SEABASS_HAVE_TAGLIB
    infrastructure::audio::TagLibMetadataProbe builtProbe;
    infrastructure::audio::TagLibTagReader builtTags;
#else
    application::NullTrackMetadataProbe builtProbe;
    application::NullTrackTagReader builtTags;
#endif
    application::TrackMetadataProbe &probe = request.probe ? *request.probe : builtProbe;
    application::TrackTagReader &tags = request.tags ? *request.tags : builtTags;
    std::map<std::string, const domain::Track *> sourceTrackOf;
    for (const domain::Track &track : inPlaylist) {
        sourceTrackOf.emplace(track.filePath, &track);
    }
    const QString sourcePioneer =
        source.catalogs.rekordbox || source.catalogs.oneLibrary
            ? QString::fromStdString(catalogPathForFormat(sourceLibrary, "rekordbox"))
            : QString();
    const QString sourceEngine =
        source.catalogs.engine ? QString::fromStdString(catalogPathForFormat(sourceLibrary, "engine")) : QString();
    const playlist_export_rules::EngineMainCueUntouched untouched = mainCueLookupOf(sourceEngine);
    moment->stick = request.sourceStick;
    moment->pictureReader = request.pictureReader;
    moment->coverReader = request.coverReader;
    moment->readAgain = [sourceLibrary, libraries = source.catalogs.present(), sourcePioneer,
                         sourceEngine](const application::CancellationToken &now) {
        return tracksNow(sourceLibrary, libraries, sourcePioneer, sourceEngine, now);
    };
    std::vector<domain::ImportFile> files;
    // Files whose length was only guessed: it tells no two files apart.
    std::set<std::string> lengthGuessed;
    for (const std::string &file : toCopy) {
        cancel.throwIfCancelled();
        const domain::Track &track = *sourceTrackOf.at(file);
        domain::ImportFile offered;
        offered.file.format = "disk";
        offered.file.sourceId = file;
        offered.file.filePath = file;
        offered.file.filename = pathToUtf8(pathFromUtf8(file).filename());
        offered.file.fileSizeBytes = sizeOf(pathFromUtf8(file));
        if (const auto metadata = probe.read(file)) {
            offered.readable = true;
            offered.file.durationSeconds = metadata->durationSeconds;
            if (metadata->durationIsEstimated) {
                lengthGuessed.insert(file);
            }
            offered.file.title = track.title.empty() ? metadata->title : track.title;
            offered.file.artist = track.artist.empty() ? metadata->artist : track.artist;
            offered.file.album = track.album.empty() ? metadata->album : track.album;
        }
        files.push_back(std::move(offered));
    }
    domain::ImportPlanTools tools;
    tools.pathKey = pathKey;
    tools.sameBytes = [&cancel](const std::string &a, const std::string &b) { return sameBytes(a, b, cancel); };
    tools.composed = [](const std::string &path) { return application::composedPathSpelling(path); };
    domain::ImportChoices importChoices;
    // The matching decided these are not on B, or the copy was asked for:
    // a title alike is not asked about a second time.
    importChoices.importAnyway = copyAnyway;
    domain::ImportPlan plan = domain::planTrackImport(files, stick, tools, importChoices);
    cancel.throwIfCancelled();

    // Each copy keeps its place: A's analysis files name it, and a later
    // export finds the track by it.
    std::set<std::string> takenOnB;
    for (const auto &file : stick.files) {
        takenOnB.insert(pathKey(file.path));
    }
    for (const domain::Track &row : stick.libraryTracks) {
        takenOnB.insert(pathKey(row.filePath));
    }
    std::map<std::string, domain::ImportPlanEntry> planned;
    std::map<std::string, std::string> notCopied;
    // B's song alike, by the file's length where A's libraries knew none.
    std::map<std::string, std::string> alikeOnB;
    infrastructure::NameListings namesListed;
    for (domain::ImportPlanEntry &entry : plan.entries) {
        const std::string &file = entry.offered.file.filePath;
        // What would be read may be another file, or nothing (#477).
        if (const std::error_code trouble = infrastructure::nameTroubleAt(file, &namesListed)) {
            notCopied[file] = trouble.message();
            continue;
        }
        if (entry.verdict == domain::ImportVerdict::DoesNotFit) {
            prepared.fits = false;
        }
        // Asked about, B's file named or not: one whose file is gone can
        // still be copied or left out, never dropped unasked.
        if (entry.verdict == domain::ImportVerdict::PossibleDuplicate && copyAnyway.count(file) == 0) {
            alikeOnB.emplace(file, entry.existingPath);
            continue;
        }
        if (entry.verdict == domain::ImportVerdict::AlreadyOnStick && entry.inLibrary) {
            // B lists these very bytes under another name: that track goes
            // into the playlist.
            planned.emplace(file, entry);
            continue;
        }
        if (entry.verdict != domain::ImportVerdict::Import) {
            notCopied[file] = verdictWords(entry);
            continue;
        }
        const std::string place = placeUnder(file, sourceRootText);
        if (place.empty()) {
            notCopied[file] = "it is not on the stick the playlist is on";
            continue;
        }
        const std::string onB = underRoot(targetRootText, place);
        if (takenOnB.count(pathKey(onB)) > 0) {
            notCopied[file] = "the other stick has another file at /" + place;
            continue;
        }
        // What neither the walk nor a library knows of may be there all
        // the same: in a folder the walk could not read, or not audio.
        // The save would refuse the copy, and with it the whole batch.
        std::error_code ec;
        const fs::file_type there = fs::symlink_status(longPathSafe(pathFromUtf8(onB)), ec).type();
        if (ec && there != fs::file_type::not_found) {
            notCopied[file] = "whether the other stick has a file at /" + place + " could not be checked (" + ec.message()
                              + ")";
            continue;
        }
        if (there != fs::file_type::not_found) {
            notCopied[file] = "the other stick has another file at /" + place;
            continue;
        }
        // Nor one that is there and that this Mac cannot open: the copy
        // would be a second file of its name (#477).
        if (const std::error_code trouble = infrastructure::nameTroubleAt(onB, &namesListed)) {
            notCopied[file] = (trouble == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unread)
                                   ? "whether the other stick has a file at /"
                                   : "the other stick has a file at /")
                + place + ": " + trouble.message();
            continue;
        }
        cancel.throwIfCancelled();
        const StickTrackSource from = stickSourceOf(*sourceTrackOf.at(file), sourcePioneer, sourceEngine, untouched, listedOnSource);
        if (formats.count("engine") > 0 && domain::anyCueAtAGuess(domain::withoutJunkCues(from.cues))) {
            notCopied[file] =
                std::string(CuesWithoutAPlace) + ". Check that the file plays, then export the playlist again";
            continue;
        }
        if (const std::string refusal =
                analysisRefusal(from, "/" + place, entry.offered.file.fileSizeBytes,
                                lengthGuessed.count(file) > 0 ? 0.0 : entry.offered.file.durationSeconds);
            !refusal.empty()) {
            notCopied[file] = refusal;
            continue;
        }
        takenOnB.insert(pathKey(onB));
        entry.destination = place;
        planned.emplace(file, entry);
    }
    for (Row &row : prepared.rows) {
        const bool copying = row.status == Row::Status::Copy || (row.status == Row::Status::Unsure && row.choice == "copy");
        if (!copying) {
            continue;
        }
        if (const auto alike = alikeOnB.find(row.sourceFile); alike != alikeOnB.end()) {
            if (playlist_export_rules::askAboutAlike(row, alike->second, request.choices)) {
                ++prepared.openQuestions;
            }
        } else if (const auto why = notCopied.find(row.sourceFile); why != notCopied.end()) {
            row.status = Row::Status::LeftOut;
            row.reason = why->second;
            // Nothing left to answer: an Unsure row's "copy" does not
            // stay on as a choice the page would show.
            row.answered = false;
            row.choice.clear();
        } else if (const auto entry = planned.find(row.sourceFile); entry != planned.end()) {
            if (entry->second.verdict == domain::ImportVerdict::AlreadyOnStick) {
                row.status = Row::Status::OnTarget;
                row.targetFile = entry->second.existingPath;
                row.reason = "the other stick has the very same file";
                // The same track as one the matching found the same: what
                // B's rows hold of it may differ from A's all the same.
                // Of the files B has under that key, the one it is (#435).
                std::optional<std::size_t> named;
                if (const auto atKey = targetByKey.find(pathKey(row.targetFile)); atKey != targetByKey.end()) {
                    named = atKey->second.size() == 1 ? std::optional<std::size_t>(atKey->second.front())
                                                      : targetNamed(atKey->second, row.targetFile);
                    if (!named) {
                        row.status = Row::Status::LeftOut;
                        row.reason = "The other stick has this very file beside another whose name differs only in "
                                     "capitals or accents, and Seabass can't tell which one its entries are, so the "
                                     "track was left out."
                                     + advice;
                        row.targetFile.clear();
                        continue;
                    }
                }
                const auto onA = sourceTrackOf.find(row.sourceFile);
                if (named && onA != sourceTrackOf.end()) {
                    const domain::Track *onB = &targetTracks[*named];
                    row.targetCueCount = cueCountOf(*onB);
                    row.targetBpm = onB->bpm;
                    const auto difference = playlist_export_rules::differenceOf(*onA->second, *onB);
                    if (!difference.text.empty()) {
                        playlist_export_rules::askAboutDifference(row, difference);
                        row.answered = false;
                        row.choice.clear();
                        const auto chosen = request.choices.differing.find(row.sourceFile);
                        if (chosen != request.choices.differing.end()) {
                            row.answered = true;
                            row.choice = chosen->second ? "keep" : "leave";
                        } else {
                            ++prepared.openQuestions;
                        }
                    }
                }
            } else {
                row.targetFile = underRoot(targetRootText, entry->second.destination);
                row.bytes = entry->second.offered.file.fileSizeBytes;
                prepared.bytesToCopy += row.bytes;
            }
        }
    }

    const auto count = [&] {
        prepared.toCopy = prepared.onTarget = prepared.unsure = prepared.differing = prepared.leftOut = 0;
        for (const Row &row : prepared.rows) {
            const bool copying = row.status == Row::Status::Copy || (row.status == Row::Status::Unsure && row.choice == "copy");
            if (copying) {
                ++prepared.toCopy;
            } else if (row.status == Row::Status::OnTarget) {
                ++prepared.onTarget;
            } else if (row.status == Row::Status::Unsure) {
                ++prepared.unsure;
            } else if (row.status == Row::Status::Differs) {
                ++prepared.differing;
            } else {
                ++prepared.leftOut;
            }
        }
    };
    count();
    if (formats.count("engine") > 0) {
        std::vector<std::string> behind;
        for (const Row &row : prepared.rows) {
            const bool copying = row.status == Row::Status::Copy || (row.status == Row::Status::Unsure && row.choice == "copy");
            if (const auto track = sourceTrackOf.find(row.sourceFile);
                copying && track != sourceTrackOf.end() && playlist_export_rules::engineCuesStayBehind(*track->second, untouched)) {
                behind.push_back(track->second->title);
            }
        }
        if (!behind.empty()) {
            prepared.warnings.push_back(playlist_export_rules::engineCuesStayBehindWarning(behind));
        }
    }
    {
        std::vector<std::string> unread;
        std::vector<std::string> cuesUnread;
        std::vector<std::string> artworkUnread;
        std::vector<std::string> commentUnread;
        for (const Row &row : prepared.rows) {
            const bool copying = row.status == Row::Status::Copy || (row.status == Row::Status::Unsure && row.choice == "copy");
            const auto track = sourceTrackOf.find(row.sourceFile);
            if (!copying || track == sourceTrackOf.end()) {
                continue;
            }
            const domain::Track &t = *track->second;
            if (t.namesUnread) {
                unread.push_back(t.title);
            }
            // What export.pdb holds and could not read goes without (#508).
            if (t.cuesDamaged) {
                cuesUnread.push_back(t.title);
            }
            if (t.artworkUnread) {
                artworkUnread.push_back(t.title);
            }
            if (t.commentUnread) {
                commentUnread.push_back(t.title);
            }
        }
        if (!unread.empty()) {
            prepared.warnings.push_back(playlist_export_rules::namesUnreadWarning(unread));
        }
        if (!cuesUnread.empty()) {
            prepared.warnings.push_back(playlist_export_rules::cuesUnreadWarning(cuesUnread));
        }
        if (!artworkUnread.empty()) {
            prepared.warnings.push_back(playlist_export_rules::artworkUnreadWarning(artworkUnread));
        }
        if (!commentUnread.empty()) {
            prepared.warnings.push_back(playlist_export_rules::commentUnreadWarning(commentUnread));
        }
    }
    if (prepared.openQuestions > 0 || !prepared.fits || !playlist) {
        return prepared;
    }

    // Every question answered: one plan in A's order, the copies and B's
    // tracks alike, and the changes of one save.
    domain::ImportPlan orderedPlan;
    for (const Row &row : prepared.rows) {
        const bool copying = row.status == Row::Status::Copy || (row.status == Row::Status::Unsure && row.choice == "copy");
        if (copying) {
            if (const auto entry = planned.find(row.sourceFile); entry != planned.end()) {
                orderedPlan.entries.push_back(entry->second);
            }
            continue;
        }
        const bool fromB = row.status == Row::Status::OnTarget
                           || (row.status == Row::Status::Differs && row.choice == "keep")
                           || (row.status == Row::Status::Unsure && !row.choice.empty() && row.choice != "copy");
        if (!fromB || row.targetFile.empty()) {
            continue;
        }
        domain::ImportPlanEntry entry;
        entry.offered.file.format = "disk";
        entry.offered.file.filePath = row.sourceFile;
        entry.offered.file.sourceId = row.sourceFile;
        entry.offered.file.filename = pathToUtf8(pathFromUtf8(row.sourceFile).filename());
        entry.offered.readable = true;
        entry.verdict = domain::ImportVerdict::AlreadyOnStick;
        entry.existingPath = row.targetFile;
        entry.inLibrary = true;
        moment->othersOnTarget = true;
        orderedPlan.entries.push_back(std::move(entry));
    }

    ImportTarget into;
    into.stickRoot = pathToQString(targetRoot);
    into.pioneerRoot = targetPioneer;
    into.enginePath = targetEngine;
    into.libraries = libraries;
    into.coverReader = request.coverReader;
    into.pictureReader = request.pictureReader;
    into.stickSource = [&, untouched](const std::string &file) -> std::optional<StickTrackSource> {
        const auto track = sourceTrackOf.find(file);
        if (track == sourceTrackOf.end()) {
            return std::nullopt;
        }
        StickTrackSource from = stickSourceOf(*track->second, sourcePioneer, sourceEngine, untouched, listedOnSource);
        from.moment = moment;
        const auto stamp = moment->analysisFiles.find(from.analysisFile);
        from.analysisStamp = from.analysisFile.empty()              ? std::string()
                             : stamp == moment->analysisFiles.end() ? NotStamped
                                                                    : stamp->second;
        return from;
    };

    // What B's libraries say of each of its files.
    struct Listed
    {
        OnStickTrack track;
        std::map<std::string, std::set<std::string>> playlistsIn;
    };
    std::map<std::string, Listed> listed;
    // A file's entry in `listed`: by its key, and where B has more than
    // one file under that key, by which of them it is too, or as one
    // that cannot be told (#435).
    const std::string apart(1, '\0');
    const auto listedKey = [&](const std::string &file) {
        std::string key = pathKey(file);
        if (!targetSpellsTwice) {
            return key;
        }
        const auto atKey = targetByKey.find(key);
        if (atKey == targetByKey.end() || atKey->second.size() < 2) {
            return key;
        }
        // A row whose file is gone is no second row of a file there.
        if (gone(file)) {
            return key + apart + "gone" + apart + file;
        }
        const auto named = targetNamed(atKey->second, file);
        return key + apart + (named ? std::to_string(*named) : std::string("?"));
    };
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> byLibrary[] = {
        {"rekordbox", &target.catalogs.rekordbox}, {"onelibrary", &target.catalogs.oneLibrary}, {"engine", &target.catalogs.engine}};
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            Listed &known = listed[listedKey(row.filePath)];
            if (!known.track.listedIn.contains(QLatin1String(library))) {
                known.track.listedIn << QLatin1String(library);
            } else if (!known.track.severalRowsIn.contains(QLatin1String(library))) {
                known.track.severalRowsIn << QLatin1String(library);
            }
            if (known.track.title.isEmpty()) {
                known.track.title = QString::fromStdString(row.title);
            }
            for (const auto &membership : row.playlists) {
                known.playlistsIn[library].insert(membership.name);
            }
        }
    }
    const OnStickLookup onStick = [&](const std::string &file, const std::string &name) {
        const std::string key = listedKey(file);
        const auto known = listed.find(key);
        if (known == listed.end()) {
            return OnStickTrack{};
        }
        OnStickTrack track = known->second.track;
        // A row of that key that cannot be told to be another file's may
        // be this one's: as a second row of it, the track is left out.
        if (const auto cut = key.find(apart); cut != std::string::npos) {
            if (const auto unsure = listed.find(key.substr(0, cut) + apart + "?");
                unsure != listed.end() && unsure != known) {
                for (const QString &library : unsure->second.track.listedIn) {
                    if (!track.severalRowsIn.contains(library)) {
                        track.severalRowsIn << library;
                    }
                }
            }
        }
        for (const auto &[library, playlists] : known->second.playlistsIn) {
            // Only of B's very playlist: a membership of another node that
            // reads the same is not one of it.
            const QString in = QString::fromStdString(library);
            if (!where.having.contains(in) || where.spellingShared.contains(in)) {
                continue;
            }
            if (playlists.count(name) > 0) {
                track.inPlaylist << QString::fromStdString(library);
            }
        }
        return track;
    };

    prepared.staging = stageTrackImport(orderedPlan, into, tags, probe, request.date, playlist, onStick);
    if (!prepared.staging.refusal.empty()) {
        prepared.refusal = prepared.staging.refusal;
        prepared.staging = {};
        return prepared;
    }
    // What the staging left out says why on its row; a track in the
    // playlist on B already is there, which is what was asked.
    for (const LeftOut &left : prepared.staging.leftOut) {
        for (Row &row : prepared.rows) {
            if (row.sourceFile != left.sourceFile) {
                continue;
            }
            if (left.onStick) {
                row.status = Row::Status::OnTarget;
                row.reason = left.why;
            } else {
                if (row.status == Row::Status::Copy || row.choice == "copy") {
                    prepared.bytesToCopy -= std::min(prepared.bytesToCopy, row.bytes);
                }
                row.status = Row::Status::LeftOut;
                row.choice.clear();
                row.reason = left.why;
            }
        }
    }
    if (catalogFilesStamp(sourceLibrary) != sourceCatalogsBefore) {
        prepared.refusal = "This stick's libraries changed while the export was prepared (a restore or another "
                           "program wrote them), so what was read of its tracks may not match their files now. "
                           "Nothing is staged. Export the playlist again.";
        prepared.staging = {};
        return prepared;
    }
    count();
    prepared.staged = !prepared.staging.changes.empty();
    return prepared;
}

}  // namespace seabass::gui
