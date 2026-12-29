// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "application/path_key.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/product_names.hpp"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/playlist_name_rule.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/playlist_order.hpp"
#include "domain/sync_planning.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "domain/playlist_tree_order.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/local/engine_folder_marks.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *CreateLabel = "playlist-create";
constexpr const char *RemoveLabel = "playlist-remove";
constexpr const char *AddLabel = "playlist-add";
constexpr const char *MoveLabel = "playlist-move";
constexpr const char *RenameLabel = "playlist-rename";

// Spelled one way, lexically_normal(): a root that arrives with '/' (a
// QString from pathToQString) joined with fs::path's '\' on Windows read
// C:/x/PIONEER\rekordbox\export.pdb, one file spelled unlike every other
// mention of it. The backup plan already compares by normalizedPathKey();
// the targets it lists are now spelled as their platform spells them.
std::string exportPdbOf(const std::string &pioneerRoot)
{
    return pathToUtf8((pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb").lexically_normal());
}

std::string engineDbOf(const std::string &enginePath)
{
    return pathToUtf8((pathFromUtf8(enginePath) / "Database2" / "m.db").lexically_normal());
}

// Each node of a playlist tree (export.pdb's or OneLibrary's) with its
// full path, spelled by walking up its parents. The nodes are copies, not
// pointers into `tree`: every caller hands it the tree as a temporary
// (`for (... : spelledPaths(rows.playlistTree()))`), which a range-for
// does not keep alive past its initializer before C++23's P2718 (GCC 13
// has not got it), so pointers into it were read after it was freed
// (AddressSanitizer: the scan's playlistPathsIn and every playlist edit's
// pdbPlaylistIds, the second a write path).
template<typename Node>
std::vector<std::pair<Node, std::string>> spelledPaths(const std::vector<Node> &tree)
{
    std::map<decltype(Node::id), const Node *> byId;
    for (const auto &n : tree) {
        byId[n.id] = &n;
    }
    std::vector<std::pair<Node, std::string>> spelled;
    for (const auto &n : tree) {
        std::string path = n.name;
        int guard = 0;
        for (auto p = n.parentId; p != 0 && byId.count(p) && guard < 64; p = byId.at(p)->parentId, ++guard) {
            path = byId.at(p)->name + "/" + path;
        }
        spelled.emplace_back(n, std::move(path));
    }
    return spelled;
}

// `tree` in the order the players show it: a folder, then what it holds,
// siblings by `orderOf` (rekordbox sort_order, OneLibrary sequenceNo).
template<typename Node, typename OrderOf>
std::vector<Node> inPlayerOrder(const std::vector<Node> &tree, OrderOf orderOf)
{
    std::vector<domain::PlaylistOrderRow> rows;
    rows.reserve(tree.size());
    for (const auto &n : tree) {
        rows.push_back({static_cast<std::int64_t>(n.id), static_cast<std::int64_t>(n.parentId), orderOf(n)});
    }
    std::vector<Node> ordered;
    ordered.reserve(tree.size());
    for (const domain::PlaylistOrderSlot &slot : domain::flattenPlaylistTree(rows)) {
        ordered.push_back(tree[slot.index]);
    }
    return ordered;
}

// Each node's titles from the top level down, in the tree's order, with
// the path they spell: a title may hold a "/", so the path alone cannot
// be cut back into them (#327, #328).
template<typename Node>
std::vector<std::pair<Node, std::vector<std::string>>> titleChains(const std::vector<Node> &tree)
{
    std::map<decltype(Node::id), const Node *> byId;
    for (const auto &n : tree) {
        byId[n.id] = &n;
    }
    std::vector<std::pair<Node, std::vector<std::string>>> chains;
    for (const auto &n : tree) {
        std::vector<std::string> titles{n.name};
        int guard = 0;
        for (auto p = n.parentId; p != 0 && byId.count(p) && guard < 64; p = byId.at(p)->parentId, ++guard) {
            titles.insert(titles.begin(), byId.at(p)->name);
        }
        chains.emplace_back(n, std::move(titles));
    }
    return chains;
}

std::string joinedTitles(const std::vector<std::string> &titles)
{
    std::string out;
    for (size_t i = 0; i < titles.size(); ++i) {
        out += (i ? "/" : "") + titles[i];
    }
    return out;
}

// The titles of the first node spelling `path`; none when there is none.
template<typename Node>
std::vector<std::string> titlesAt(const std::vector<Node> &tree, const std::string &path)
{
    for (const auto &[node, titles] : titleChains(tree)) {
        if (joinedTitles(titles) == path) {
            return titles;
        }
    }
    return {};
}

// The nodes a rename of `path` is about, each with its titles: the one
// `titles` name, else (asked without titles, or not here) every node
// spelling the path (#324).
template<typename Node>
std::vector<std::pair<Node, std::vector<std::string>>> nodesToRename(const std::vector<Node> &tree, const std::string &path,
                                                                    const std::vector<std::string> &titles)
{
    std::vector<std::pair<Node, std::vector<std::string>>> named;
    std::vector<std::pair<Node, std::vector<std::string>>> spelled;
    for (const auto &[node, chain] : titleChains(tree)) {
        if (!titles.empty() && chain == titles) {
            named.emplace_back(node, chain);
        }
        if (joinedTitles(chain) == path) {
            spelled.emplace_back(node, chain);
        }
    }
    return named.empty() ? spelled : named;
}

// The path of the playlist of these titles once its own is `newName`;
// empty without titles.
std::string renamedPathOf(std::vector<std::string> titles, const std::string &newName)
{
    if (titles.empty()) {
        return {};
    }
    titles.back() = newName;
    return joinedTitles(titles);
}

// export.pdb's playlists (and folders) spelling a full path, by walking
// its tree. Two when a folder holds two of one name, or a name holds a
// "/" that reads as a folder.
std::vector<uint32_t> pdbPlaylistIds(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path)
{
    std::vector<uint32_t> ids;
    for (const auto &[node, spelled] : spelledPaths(rows.playlistTree())) {
        if (spelled == path) {
            ids.push_back(node.id);
        }
    }
    return ids;
}

// Whether a node of the tree spelling `path` is a folder: it takes no
// entries, and one written against it is a row no player reads.
template<typename Node>
bool folderAt(const std::vector<Node> &tree, const std::string &path)
{
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        if (spelled == path && node.isFolder) {
            return true;
        }
    }
    return false;
}

// Whether a node spelling `path` has a child in the tree: deleting it
// would take that along. By parent ids, so a root playlist whose name
// holds a "/" ("X/Y") is not taken for a child of "X".
template<typename Node>
bool nodesBelow(const std::vector<Node> &tree, const std::string &path)
{
    std::set<decltype(Node::id)> atPath;
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        if (spelled == path) {
            atPath.insert(node.id);
        }
    }
    return std::any_of(tree.begin(), tree.end(), [&](const Node &n) { return atPath.count(n.parentId) > 0; });
}

// Whether a playlist spelling `path` in Engine's library at
// `engineLibraryPath` has playlists below it. Engine's delete takes those
// along (deleteEnginePlaylistById). By the reader's tree, as nodesBelow.
bool enginePlaylistsBelow(const std::string &engineLibraryPath, const std::string &path)
{
    const auto playlists = infrastructure::engine::listEnginePlaylists(engineLibraryPath);
    return std::any_of(playlists.begin(), playlists.end(),
                       [&](const auto &info) { return info.path == path && info.hasChildren; });
}

// The libraries in `found` or `told`, each once, in the stick's order:
// what apply() found left alone, with what the stager left out.
QStringList leftAloneIn(const QStringList &found, const QStringList &told)
{
    QStringList libraries;
    for (const char *name : {"rekordbox", "onelibrary", "engine"}) {
        const QString library = QString::fromLatin1(name);
        if (found.contains(library) || told.contains(library)) {
            libraries << library;
        }
    }
    return libraries;
}

// "rekordbox", "OneLibrary and Engine": the libraries named for a person.
QString spokenLibraries(const QStringList &libraries)
{
    QStringList names;
    for (const QString &l : libraries) {
        names << (l == QLatin1String("onelibrary") ? QStringLiteral("OneLibrary")
                  : l == QLatin1String("engine")   ? productName(domain::product_names::kEngineDj)
                                                   : productName(domain::product_names::kRekordbox));
    }
    if (names.size() <= 1) {
        return names.join(QString());
    }
    const QString last = names.takeLast();
    return names.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last;
}

// The adds of this save that got their file into no library, for the delete
// of a playlist with its tracks (#587). Files by their normalizedPathKey.
struct AddsNotTaken
{
    struct Add
    {
        QString id;
        bool gone = false;  // the playlist is not on the stick any more
    };
    // Each add stands here until it got somewhere, by its playlist.
    std::map<std::string, std::map<std::string, Add>> adds;
    // The other halves of moves, left alone for that.
    std::map<std::string, std::set<QString>> removals;
    std::set<std::string> deletedPlaylists;  // by this save
    // Changes whose own sentence is left out: one was said of the track.
    std::set<QString> said;
};

AddsNotTaken &addsNotTaken(SaveContext &ctx)
{
    static const std::string key = "playlist-edits:adds-not-taken";
    return ctx.sharedForWholeSave<AddsNotTaken>(key, [] { return std::make_unique<AddsNotTaken>(); });
}

// What a playlist edit left alone in a library because of what the node
// at its path is there (a folder, or a playlist holding others), for the
// save's summary: said once the save has landed with the change in it, so
// a save that went back says nothing (SaveContext::addSummaryNote).
struct LeftAloneNotes
{
    std::vector<std::pair<QString, QString>> notes;  // change id, sentence
};

void noteLeftAlone(SaveContext &ctx, const QString &changeId, const QString &sentence)
{
    static const std::string key = "playlist-edits:left-alone";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<LeftAloneNotes>(key, [&]() {
        created = true;
        return std::make_unique<LeftAloneNotes>();
    });
    notes.notes.emplace_back(changeId, sentence);
    if (created) {
        ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
            const auto *landed = ctx.sharedForWholeSaveIfPresent<LeftAloneNotes>(key);
            if (landed == nullptr) {
                return;
            }
            // Once, however many tracks of one playlist it is said for.
            std::set<QString> told;
            for (const auto &[id, said] : landed->notes) {
                if (after.appliedIds.contains(id) && !addsNotTaken(ctx).said.contains(id) && told.insert(said).second) {
                    ctx.addSummaryNote(said);
                }
            }
        });
    }
}

// The one playlist at `path`, or nothing when there is none; throws when
// there are several, since editing by path would have to guess.
std::optional<uint32_t> pdbPlaylistId(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path)
{
    const auto ids = pdbPlaylistIds(rows, path);
    if (ids.size() > 1) {
        throw std::runtime_error("rekordbox has " + std::to_string(ids.size()) + " playlists named \"" + path + "\"");
    }
    return ids.empty() ? std::nullopt : std::optional<uint32_t>(ids.front());
}

// The Engine id of the one playlist spelled `path`, resolved once so the
// writes that follow go by id (#324); nullopt when there is none. Throws,
// saying so, when several are spelled so.
std::optional<std::int64_t> engineListIdOf(const FormatWriteSession &session, const std::string &path)
{
    const auto ids = djsEnginePlaylistsAtPath(session, path);
    if (ids.size() > 1) {
        throw std::runtime_error("Engine has " + std::to_string(ids.size()) + " playlists named \"" + path
                                 + "\", so it is not clear which one is meant and nothing was written. Rename one of "
                                   "them in Engine DJ, then open this page again.");
    }
    if (ids.empty()) {
        return std::nullopt;
    }
    return ids.front();
}

// The stick root of a PIONEER folder, where the pairing file lives.
std::string stickRootOfPioneer(const QString &pioneerRoot)
{
    return infrastructure::paths::normalStickRootForCatalogPath(pioneerRoot.toStdString());
}

// #361: the "<name> tracks" playlists paired so far, kept for the whole
// save: read from the stick once, by the first change that meets such a
// folder; what a change pairs joins it once that change has landed, and
// one rolled back leaves nothing behind. The file is written once, after
// export.pdb and exportLibrary.db are committed (onFinishLast): pairs on
// the stick never name a playlist that a failed commit took back, and a
// save that goes back whole puts the file back with the rest.
struct TracksChildrenSave
{
    std::string stickRoot;
    std::optional<domain::PlaylistTracksChildren> landed;
    std::optional<domain::PlaylistTracksChildren> pending;
    bool dirty = false;
    bool hooked = false;
};

std::shared_ptr<TracksChildrenSave> tracksChildrenSaveOf(SaveContext &ctx, const std::string &stickRoot)
{
    return ctx.sharedForWholeSave<std::shared_ptr<TracksChildrenSave>>(
        "playlist-tracks-children:" + stickRoot, [&]() {
            auto state = std::make_shared<TracksChildrenSave>();
            state->stickRoot = stickRoot;
            return std::make_unique<std::shared_ptr<TracksChildrenSave>>(std::move(state));
        });
}

struct TracksChildren
{
    domain::PlaylistTracksChildren pairs;
};

TracksChildren tracksChildrenOf(SaveContext &ctx, const std::string &stickRoot)
{
    const auto state = tracksChildrenSaveOf(ctx, stickRoot);
    if (!state->landed) {
        std::string error;
        auto read = infrastructure::local::readPlaylistTracksChildren(pathFromUtf8(stickRoot), &error);
        if (!read) {
            throw std::runtime_error("Seabass cannot read its list of the playlists that hold an Engine playlist's "
                                     "own tracks on the Pioneer side (" + error + "), so nothing was changed. Restore "
                                     "the file from a backup in Manage Backups, or remove it to have Seabass start "
                                     "that list again.");
        }
        state->landed = std::move(*read);
    }
    // What this same change has staged so far, when it is made of several.
    return {state->pending ? *state->pending : *state->landed};
}

// The pairs as this change left them: they join the save's once the
// change has landed, and are written when the save is committed.
void stageTracksChildren(SaveContext &ctx, const std::string &stickRoot, domain::PlaylistTracksChildren pairs)
{
    const auto state = tracksChildrenSaveOf(ctx, stickRoot);
    state->pending = std::move(pairs);
    if (state->hooked) {
        return;
    }
    state->hooked = true;
    ctx.onChangeEnd([state](bool landed) {
        if (state->pending && landed) {
            state->landed = std::move(*state->pending);
            state->dirty = true;
        }
        state->pending.reset();
    });
    ctx.onFinishLast([state, &ctx](bool) {
        if (ctx.saveFailed() || !state->dirty || !state->landed) {
            return;
        }
        // The undo copy (filesToBackup()) was taken before the first
        // change: nothing to copy here.
        std::string error;
        if (!infrastructure::local::writePlaylistTracksChildren(
                pathFromUtf8(state->stickRoot), *state->landed, [](const std::string &) {}, &error)) {
            throw std::runtime_error("Seabass cannot record which playlist holds an Engine playlist's own tracks on "
                                     "the Pioneer side (" + error + "), so the save was taken back. Check that the "
                                     "stick is not full or read only, then save again.");
        }
    });
}

// The undo copy of the pairing file, for a change that may write it
// (#361): Undo puts it back, or removes it when there was none.
BackupTarget tracksChildrenBackup(const QString &pioneerRoot, const char *label)
{
    BackupTarget pairs{pathToUtf8(infrastructure::paths::stickPlaylistTracksChildren(
                           pathFromUtf8(stickRootOfPioneer(pioneerRoot)))),
                       label};
    pairs.removeOnRestoreIfAbsent = true;
    return pairs;
}

// One library's tree, as the child lookup reads it.
struct TreeNode
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    bool isFolder = false;
    std::string name;
};

template<typename Node>
std::vector<TreeNode> treeNodesOf(const std::vector<Node> &tree)
{
    std::vector<TreeNode> nodes;
    for (const auto &node : tree) {
        nodes.push_back({static_cast<std::int64_t>(node.id), static_cast<std::int64_t>(node.parentId), node.isFolder,
                         node.name});
    }
    return nodes;
}

// Engine's rows that are certainly `file`'s (#479).
std::vector<std::int64_t> engineIdsOf(SaveContext &ctx, infrastructure::engine::EngineTrackFileIndex &index,
                                      const std::string &file)
{
    infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
    return index.idsForFile(file, spellings, &askWhoseRow(ctx));
}

// #479. For an edit of `files` in a playlist, by the libraries it writes:
// those whose only rows for one of them may be another file's, and those
// with such a row beside the file's own.
struct RowsNotTold
{
    std::set<std::string> only;
    std::set<std::string> beside;
};
RowsNotTold rowsNotTold(SaveContext &ctx, const QStringList &libraries, const QString &pioneerRoot, const QString &enginePath,
                        const std::vector<std::string> &files, const char *label)
{
    RowsNotTold out;
    const std::string pioneer = pioneerRoot.toStdString();
    for (const std::string &file : files) {
        learnTwoTracks(ctx, pioneer, enginePath.toStdString(), file);
    }
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, label);
        for (const std::string &file : files) {
            auto &ask = askWhoseRow(ctx);
            const bool has = !sharedPdbRows(ctx, session).trackIdsForFile(pioneer, file, &ask).empty();
            if (ask.unsure) {
                (has ? out.beside : out.only).insert("rekordbox");
            }
        }
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
        for (const std::string &file : files) {
            auto &ask = askWhoseRow(ctx);
            try {
                const bool has = !sharedOneLibraryWriter(ctx, pioneer).contentIdsForFile(file, ask).empty();
                if (ask.unsure) {
                    (has ? out.beside : out.only).insert("onelibrary");
                }
            } catch (const infrastructure::onelibrary::OneLibraryRowInTwoSpellings &) {
                // Both are the file's: the edit says so itself.
            }
        }
    }
    if (libraries.contains(QStringLiteral("engine"))) {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), 1, label);
        for (const std::string &file : files) {
            auto &index = sharedEngineTrackFiles(ctx, session);
            auto &ask = askWhoseRow(ctx);
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            const bool has = !index.idsForFile(file, spellings, &ask).empty();
            if (ask.unsure) {
                (has ? out.beside : out.only).insert("engine");
            }
        }
    }
    return out;
}

// Such an edit left alone, before any library is written: `what` as "\"T\"
// was not added to \"P\"", `then` for rowNotToldAdvice().
ChangeOutcome leftAloneNotTold(SaveContext &ctx, const QString &changeId, const QString &what,
                               const std::set<std::string> &formats, const QString &then)
{
    ctx.log().record("playlist-edit: " + what.toStdString() + ": the stick does not tell which file a row means");
    noteLeftAlone(ctx, changeId, QStringLiteral("%1: %2. %3").arg(what, rowNotToldWhy(formats), rowNotToldAdvice(then)));
    return ChangeOutcome::leaveAlone();
}

// Whether every one of `files` (absolute, on the stick) is a track of the
// Engine playlist `engineId`: none is no. How a child Seabass paired is
// told from another playlist that took its id after it was deleted
// (export.pdb and OneLibrary both give a new playlist the highest id
// plus one again).
bool onlyEngineTracks(SaveContext &ctx, const QString &enginePath, std::int64_t engineId,
                      const std::vector<std::string> &files, const char *label)
{
    if (files.empty()) {
        return false;
    }
    FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), 1, label);
    const auto members = infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), engineId);
    const std::set<std::int64_t> inList(members.begin(), members.end());
    auto &index = sharedEngineTrackFiles(ctx, session);
    for (const auto &file : files) {
        const auto ids = engineIdsOf(ctx, index, file);
        if (std::none_of(ids.begin(), ids.end(), [&](std::int64_t id) { return inList.count(id) > 0; })) {
            return false;
        }
    }
    return true;
}

// onlyEngineTracks() for a look before anything of Engine is written:
// through the save's Engine session when one is open (it sees this save's
// writes), else from the stick's read copy. Never opens a session itself,
// which would back m.db up for a save that does not write it.
bool onlyEngineTracksRead(SaveContext &ctx, const QString &enginePath, std::int64_t engineId,
                          const std::vector<std::string> &files)
{
    if (files.empty() || enginePath.isEmpty()) {
        return false;
    }
    const std::string engine = enginePath.toStdString();
    if (existingFormatWriteSession(ctx, "engine", engine)) {
        return onlyEngineTracks(ctx, enginePath, engineId, files, "playlist");
    }
    const auto members =
        infrastructure::engine::engineTrackIdsInPlaylistById(engine, engineId, infrastructure::ReadFor::Reading);
    const std::set<std::int64_t> inList(members.begin(), members.end());
    infrastructure::engine::EngineTrackFileIndex index(engine, engine, infrastructure::ReadFor::Reading);
    return std::all_of(files.begin(), files.end(), [&](const std::string &file) {
        const auto ids = file.empty() ? std::vector<std::int64_t>{} : engineIdsOf(ctx, index, file);
        return std::any_of(ids.begin(), ids.end(), [&](std::int64_t id) { return inList.count(id) > 0; });
    });
}

}  // namespace

bool onlyEngineTracksBeforeWrite(SaveContext &ctx, const QString &enginePath, std::int64_t engineId,
                                 const std::vector<std::string> &files)
{
    return onlyEngineTracksRead(ctx, enginePath, engineId, files);
}

std::vector<std::string> pdbPlaylistFiles(const infrastructure::rekordbox::PdbRowWriter &rows,
                                          const std::string &stickRoot, std::uint32_t playlistId)
{
    std::map<std::uint32_t, std::string> paths;
    for (const auto &row : rows.trackPathRows()) {
        paths[row.id] = row.filePath;
    }
    std::vector<std::string> files;
    for (const auto id : rows.playlistTrackIds(playlistId)) {
        const auto at = paths.find(id);
        files.push_back(at == paths.end() ? std::string()
                                          : infrastructure::rekordbox::trackFilePathOnStick(stickRoot, at->second));
    }
    return files;
}

std::vector<std::string> oneLibraryPlaylistFiles(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                                 const std::string &stickRoot, std::int64_t playlistId)
{
    std::map<std::int64_t, std::string> paths;
    for (const auto &[id, path] : writer.contentPaths()) {
        paths[id] = path;
    }
    std::vector<std::string> files;
    for (const auto &[content, sequence] : writer.playlistContentById(playlistId)) {
        const auto at = paths.find(content);
        files.push_back(at == paths.end() ? std::string()
                                          : infrastructure::rekordbox::trackFilePathOnStick(stickRoot, at->second));
    }
    return files;
}

namespace
{

// #361. The child the pairing of `format`'s folder `folderId` names, when
// Seabass can show it is the one it made for the Engine playlist
// `engineId`: still a playlist in that folder, and still named
// "<folder> tracks", or renamed in a folder still at the pairing's Engine
// path and holding only tracks of that Engine playlist (`onlyEngine`).
// The scan folds by the same rule (domain::foldTracksChildMemberships(),
// #392). Ids are reused on the Pioneer side, so an id alone proves
// nothing, and nor does the path: a re-export may give the child's id to
// a playlist of the user's in the same folder.
enum class PairedChild { None, Valid, Gone, Stale };

PairedChild pairedChildIn(const domain::PlaylistTracksChildren &pairs, const std::string &format,
                          std::int64_t folderId, std::int64_t engineId, const std::vector<TreeNode> &tree,
                          const std::function<bool(std::int64_t)> &onlyEngine,
                          std::int64_t &childId)
{
    const domain::PlaylistTracksChild *pair = domain::pairedChildOf(pairs, format, folderId);
    if (!pair) {
        return PairedChild::None;
    }
    childId = pair->childId;
    const auto node = [&](std::int64_t id) -> const TreeNode * {
        const auto at = std::find_if(tree.begin(), tree.end(), [&](const TreeNode &n) { return n.id == id; });
        return at == tree.end() ? nullptr : &*at;
    };
    const TreeNode *folder = node(folderId);
    const TreeNode *child = node(pair->childId);
    const bool named = child && folder && child->name == domain::playlistTracksChildName(folder->name);
    const auto folderAtEnginePath = [&] {
        std::string path = folder->name;
        int guard = 0;
        for (const TreeNode *up = node(folder->parentId); up && guard < 64; up = node(up->parentId), ++guard) {
            path = up->name + "/" + path;
        }
        return path == pair->enginePath;
    };
    if (child && folder && child->parentId == folderId && !child->isFolder
        && (named || (folderAtEnginePath() && onlyEngine(pair->childId)))) {
        return PairedChild::Valid;
    }
    // Paired with another Engine playlist: the folder's id was given to
    // another folder since, or the Engine playlist was made again.
    return pair->engineId != engineId ? PairedChild::Stale : PairedChild::Gone;
}

// #411. Why Seabass cannot tell that the paired child of `folderId`, under
// another name, is still the one it made, as the scan says it, with
// `outcome` for what was not done; nothing when it can, or there is none.
QString unsureRenamedChildOf(SaveContext &ctx, const std::string &engine, const domain::PlaylistTracksChildren &pairs,
                             const std::string &format, const std::vector<PioneerPlaylistNode> &tree, std::int64_t folderId,
                             const std::function<std::vector<std::string>(std::int64_t)> &filesOf, const QString &outcome);

// #361. The folder `folderId` of `format` stands for an Engine playlist
// `engineId` that holds tracks of its own: the playlist in it that holds
// them. The one paired with it in `children` when Seabass can show it is
// still that one (pairedChildIn()); otherwise, when the folder is paired
// with none (or with a pairing that is stale, which goes), one made now by
// `create` ("<name> tracks", first in the folder) and paired. Nothing,
// with `why` saying what happened, why and what next, when the paired
// one is gone (deleted or moved on the Pioneer side: never made again
// unasked; `remakeGone` says it was asked for), or the folder already holds a playlist of that name that
// Seabass did not make.
// #392. Why Seabass neither writes into the folder's renamed child nor
// makes a second "<name> tracks" beside it: it cannot show the child is
// still the one it made for Engine's playlist `enginePath`. `empty`: the
// child holds no tracks to show it by. `outcome` ends the sentence with
// what happened to the edit ("nothing was changed", ...).
QString unsureTracksChildText(const QString &library, const std::string &enginePath, const QString &folderName,
                              const std::string &keptName, const std::string &childName, bool empty,
                              const QString &outcome)
{
    const QString engine = productName(domain::product_names::kEngineDj);
    const QString why = empty ? QStringLiteral("it holds no tracks that would show it.")
                              : QStringLiteral("it holds tracks that \"%1\" in %2 does not, or the folder moved.")
                                    .arg(QString::fromStdString(enginePath), engine);
    return QStringLiteral("In %1 the folder \"%2\" holds \"%3\", the playlist Seabass made for the tracks of \"%4\", "
                          "under another name, and Seabass cannot tell it is still that playlist: %5 So it neither "
                          "writes into it nor makes a second \"%6\" beside it, and %7. If it is still that playlist, "
                          "name it \"%6\" again; if not, move it out of the folder. Then try again.")
        .arg(library, folderName, QString::fromStdString(keptName), QString::fromStdString(enginePath), why,
             QString::fromStdString(childName), outcome);
}

// Whether a paired child that failed the rule (`paired`) may still be
// Seabass's: its Engine playlist is the same one (Gone), or one made
// again at the same path (Stale, the pairing naming `enginePath`).
bool unsurePairing(const std::vector<domain::PlaylistTracksChild> &pairs, const std::string &format,
                   std::int64_t folderId, PairedChild paired, const std::string &enginePath)
{
    if (paired == PairedChild::Gone) {
        return true;
    }
    const domain::PlaylistTracksChild *pair = domain::pairedChildOf(pairs, format, folderId);
    return paired == PairedChild::Stale && pair && pair->enginePath == enginePath;
}

// `unsureNow`: why the folder's paired child, under another name, may
// still be Seabass's for the Engine playlist the pairing names (#411), or
// nothing. Asked before a pairing for another Engine path is dropped.
std::optional<std::int64_t> tracksChildIn(TracksChildren &children, bool &changed, const std::string &format,
                                          const QString &library, std::int64_t folderId, std::int64_t engineId,
                                          const std::string &enginePath, const std::vector<TreeNode> &tree,
                                          const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
                                          const std::function<bool(const std::vector<std::string> &)> &onlyEngineFiles,
                                          const std::function<std::int64_t(const std::string &)> &create, QString &why,
                                          const QString &unsureOutcome, const std::function<QString()> &unsureNow,
                                          bool remakeGone = false)
{
    const auto onlyEngine = [&](std::int64_t id) { return onlyEngineFiles(filesOf(id)); };
    const auto folderAt = std::find_if(tree.begin(), tree.end(), [&](const TreeNode &n) { return n.id == folderId; });
    const TreeNode *folder = folderAt == tree.end() ? nullptr : &*folderAt;
    const QString folderName = QString::fromStdString(folder ? folder->name : enginePath);
    std::int64_t childId = 0;
    const PairedChild paired = pairedChildIn(children.pairs, format, folderId, engineId, tree, onlyEngine, childId);
    // Still in the folder, renamed, but not shown to be the one (it holds
    // tracks Engine's playlist does not, none, or the folder moved; or the
    // pairing names an Engine playlist at this path made again since):
    // perhaps the user's, perhaps Seabass's. Unsure, so neither written
    // into nor joined by a second "<name> tracks" (#392). A pairing for
    // another Engine path is a folder id given to another folder: dropped.
    if (unsurePairing(children.pairs, format, folderId, paired, enginePath)) {
        if (const auto kept = std::find_if(tree.begin(), tree.end(),
                                           [&](const TreeNode &n) {
                                               return n.id == childId && n.parentId == folderId && !n.isFolder;
                                           });
            kept != tree.end()) {
            why = unsureTracksChildText(library, enginePath, folderName, kept->name,
                                        domain::playlistTracksChildName(folder ? folder->name : enginePath),
                                        filesOf(childId).empty(), unsureOutcome);
            return std::nullopt;
        }
    }
    switch (paired) {
    case PairedChild::Valid: {
        auto pair = std::find_if(children.pairs.begin(), children.pairs.end(),
                                 [&](const auto &p) { return p.format == format && p.folderId == folderId; });
        // The same child, for the Engine playlist at that path now (made
        // again in Engine, or renamed there).
        if (pair->engineId != engineId || pair->enginePath != enginePath) {
            pair->engineId = engineId;
            pair->enginePath = enginePath;
            changed = true;
        }
        return childId;
    }
    case PairedChild::Gone:
        if (remakeGone) {
            std::erase_if(children.pairs, [&](const auto &p) { return p.format == format && p.folderId == folderId; });
            changed = true;
            break;
        }
        why = (QStringLiteral("In %1 the playlist that held the tracks of \"%2\" is gone from the folder \"%3\": it "
                             "was deleted or moved there. Seabass does not make it again by itself, so the track was "
                             "added in ")
               + productName(domain::product_names::kEngineDj)
               + QStringLiteral(" only. Sync after ") + productName(domain::product_names::kRekordbox)
               + QStringLiteral(" Export asks what to do with these tracks."))
                  .arg(library, QString::fromStdString(enginePath), folderName);
        return std::nullopt;
    case PairedChild::Stale:
        if (why = unsureNow(); !why.isEmpty()) {
            return std::nullopt;
        }
        std::erase_if(children.pairs, [&](const auto &p) { return p.format == format && p.folderId == folderId; });
        changed = true;
        break;
    case PairedChild::None:
        break;
    }
    const std::string name = domain::playlistTracksChildName(folder ? folder->name : enginePath);
    if (std::any_of(tree.begin(), tree.end(),
                    [&](const TreeNode &n) { return n.parentId == folderId && n.name == name; })) {
        why = QStringLiteral("In %1 the folder \"%2\" already holds a playlist \"%3\" that Seabass did not make, so "
                             "the track was added in Engine only. Rename that playlist, then add the track again.")
                  .arg(library, folderName, QString::fromStdString(name));
        return std::nullopt;
    }
    const std::int64_t made = create(name);
    children.pairs.push_back({format, folderId, made, engineId, enginePath});
    changed = true;
    return made;
}

void requireOneOneLibraryPlaylist(infrastructure::onelibrary::OneLibraryCueWriter &w, const std::string &path)
{
    const int n = w.playlistCountAtPath(path);
    if (n > 1) {
        throw std::runtime_error("OneLibrary has " + std::to_string(n) + " playlists named \"" + path + "\"");
    }
}

QStringList touched(const QStringList &libraries)
{
    return libraries;
}

// Where the folder-marks side store of the Engine library at `enginePath`
// lives, or nothing when the library is not on a stick or its uuid cannot
// be read: the stick root and the library's uuid, the pair the store is
// keyed by.
struct EngineMarksLocation
{
    std::filesystem::path root;
    std::string uuid;
    std::filesystem::path file;
};

std::optional<EngineMarksLocation> engineMarksLocation(const QString &enginePath)
{
    if (enginePath.isEmpty()) {
        return std::nullopt;
    }
    const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(enginePath.toStdString());
    if (stickRoot.empty()) {
        return std::nullopt;
    }
    const std::string uuid = infrastructure::engine::engineLibraryUuid(enginePath.toStdString());
    if (uuid.empty()) {
        return std::nullopt;
    }
    EngineMarksLocation loc;
    // One spelling of the separator: a root handed over with '/' and joined with
    // fs::path's '\' would read C:/x/PIONEER<folder><uuid>.tsv on Windows.
    loc.root = pathFromUtf8(stickRoot).make_preferred();
    loc.uuid = uuid;
    loc.file = infrastructure::local::engineFolderMarksFile(loc.root, uuid);
    return loc;
}

// `writesMarks`: the change may write the folder-marks side store (it
// makes, renames or moves Engine playlist rows). The others leave it
// alone and skip it: declaring it reads the Engine library's uuid, which
// opens m.db on the stick, once per change (#360 review, SHOULD 3).
std::vector<BackupTarget> backupsFor(const QStringList &libraries, const QString &pioneerRoot, const QString &enginePath,
                                     const char *label, bool writesMarks)
{
    std::vector<BackupTarget> targets;
    for (const auto &library : libraries) {
        if (library == QLatin1String("rekordbox")) {
            targets.push_back({exportPdbOf(pioneerRoot.toStdString()), label});
        } else if (library == QLatin1String("onelibrary")) {
            targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot.toStdString()), label});
        } else if (library == QLatin1String("engine")) {
            targets.push_back({engineDbOf(enginePath.toStdString()), label});
        }
    }
    if (writesMarks && libraries.contains(QLatin1String("engine"))) {
        // The folder-marks side store on the stick, which a save that
        // writes Engine playlist rows also writes: backed up with them,
        // and an absent file noted absent, so Undo Last Save removes what
        // the save created (#360 review, MUST 1).
        for (auto &target : engineFolderMarksBackupTargets(enginePath, label)) {
            targets.push_back(std::move(target));
        }
    }
    return targets;
}

// The playlists this save took tracks out of, or put one at a place in, by
// library ("rekordbox", "onelibrary", "engine") and the playlist's id there:
// a rename in the same save leaves the id.
struct PlaylistsCounted
{
    std::map<std::pair<std::string, std::int64_t>, std::vector<CountedRow>> in;
};
std::vector<CountedRow> &countedIn(SaveContext &ctx, const std::string &format, std::int64_t list)
{
    return ctx
        .sharedForWholeSave<PlaylistsCounted>("playlist-edits:counted", [] { return std::make_unique<PlaylistsCounted>(); })
        .in[{format, list}];
}

template<typename Id>
std::vector<std::int64_t> wideIds(const std::vector<Id> &ids)
{
    return std::vector<std::int64_t>(ids.begin(), ids.end());
}

// Before the rows `ids` are taken out of a playlist: where they stand.
// `order` reads the playlist, only when that is not known yet. One that
// cannot be read is no reason to leave the track in: only a place staged
// after it is counted without it then.
void countTakenOut(SaveContext &ctx, const std::string &format, std::int64_t list, const std::set<std::int64_t> &ids,
                   const std::function<std::vector<std::int64_t>()> &order)
{
    std::vector<CountedRow> &rows = countedIn(ctx, format, list);
    if (std::none_of(rows.begin(), rows.end(), [&](const CountedRow &row) { return ids.count(row.id) > 0; })) {
        try {
            rows = countedRows(rows, order());
        } catch (const std::exception &e) {
            ctx.log().record("playlist-remove: the order in " + format + " is not known: " + e.what());
            return;
        }
    }
    for (CountedRow &row : rows) {
        row.out = row.out || ids.count(row.id) > 0;
    }
}

// `order` (the library's playlist `list`, by its ids) with the one entry
// whose id is in `file` moved to `toIndex`, counted as Browse shows the
// list (CountedRow), clamped to the end. Nothing, with `why` saying so, when
// it holds the file not exactly once. `pastOneOut`: something moved in the
// list as shown, which a track taken out keeps from showing in `order`.
template<typename Id>
std::optional<std::vector<Id>> movedOrder(SaveContext &ctx, const std::string &format, std::int64_t list,
                                          const std::vector<Id> &order, const std::set<Id> &file, int toIndex,
                                          const std::string &library, std::string &why, bool *pastOneOut = nullptr)
{
    std::vector<CountedRow> &rows = countedIn(ctx, format, list);
    rows = countedRows(rows, wideIds(order));
    const auto held = std::count_if(order.begin(), order.end(), [&](Id id) { return file.count(id) > 0; });
    if (held < 2) {
        const bool placed = placeCounted(rows, std::set<std::int64_t>(file.begin(), file.end()), toIndex);
        if (pastOneOut != nullptr && placed
            && std::any_of(rows.begin(), rows.end(), [](const CountedRow &row) { return row.out; })) {
            *pastOneOut = true;
        }
    }
    if (held != 1) {
        why = held == 0 ? library + "'s playlist does not hold the file"
                        : library + "'s playlist holds the file " + std::to_string(held) + " times";
        return std::nullopt;
    }
    std::vector<Id> moved;
    for (const CountedRow &row : rows) {
        if (!row.out) {
            moved.push_back(static_cast<Id>(row.id));
        }
    }
    return moved;
}

// OneLibrary's id of the playlist at `path`, no folder.
std::optional<std::int64_t> oneLibraryListAt(infrastructure::onelibrary::OneLibraryCueWriter &writer, const std::string &path)
{
    for (const auto &[node, spelled] : spelledPaths(writer.playlistTree())) {
        if (spelled == path && !node.isFolder) {
            return node.id;
        }
    }
    return std::nullopt;
}

}  // namespace

std::vector<CountedRow> countedRows(const std::vector<CountedRow> &known, const std::vector<std::int64_t> &held)
{
    const std::set<std::int64_t> holds(held.begin(), held.end());
    std::vector<CountedRow> rows;
    std::map<std::int64_t, std::vector<std::int64_t>> outBehind;
    std::optional<std::int64_t> before;
    for (const CountedRow &row : known) {
        if (!row.out) {
            before = holds.count(row.id) > 0 ? std::optional<std::int64_t>(row.id) : before;
        } else if (holds.count(row.id) == 0) {
            if (before) {
                outBehind[*before].push_back(row.id);
            } else {
                rows.push_back({row.id, true});
            }
        }
    }
    for (const std::int64_t id : held) {
        rows.push_back({id, false});
        if (const auto behind = outBehind.find(id); behind != outBehind.end()) {
            for (const std::int64_t out : behind->second) {
                rows.push_back({out, true});
            }
            outBehind.erase(behind);
        }
    }
    return rows;
}

bool placeCounted(std::vector<CountedRow> &rows, const std::set<std::int64_t> &file, int toIndex)
{
    auto at = std::find_if(rows.begin(), rows.end(), [&](const CountedRow &row) { return !row.out && file.count(row.id) > 0; });
    if (at == rows.end()) {
        at = std::find_if(rows.begin(), rows.end(), [&](const CountedRow &row) { return file.count(row.id) > 0; });
    }
    if (at == rows.end()) {
        return false;
    }
    const CountedRow placed = *at;
    const auto from = at - rows.begin();
    rows.erase(at);
    std::set<std::int64_t> passed;
    auto to = rows.begin();
    while (to != rows.end() && (passed.count(to->id) > 0 || static_cast<int>(passed.size()) < toIndex)) {
        passed.insert(to->id);
        ++to;
    }
    const auto place = to - rows.begin();
    rows.insert(to, placed);
    return place != from;
}

// The side store's file as a backup target, when there is one: declared
// removeOnRestoreIfAbsent, so an Undo of a save that created the file
// removes it again (BackupTarget's rule; a file some other program might
// create later is not Undo's to delete, and this one is Seabass's own).
std::vector<BackupTarget> engineFolderMarksBackupTargets(const QString &enginePath, const char *label)
{
    const auto loc = engineMarksLocation(enginePath);
    if (!loc) {
        return {};
    }
    return {{pathToUtf8(loc->file), label, /*removeOnRestoreIfAbsent=*/true}};
}

std::size_t pdbPlaylistCountAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path)
{
    return pdbPlaylistIds(rows, path).size();
}

std::optional<std::uint32_t> pdbPlaylistAt(const infrastructure::rekordbox::PdbRowWriter &rows, const std::string &path)
{
    std::optional<std::uint32_t> found;
    for (const auto &[node, spelled] : spelledPaths(rows.playlistTree())) {
        if (spelled != path) {
            continue;
        }
        if (found) {
            throw std::runtime_error("rekordbox has more than one playlist named \"" + path + "\"");
        }
        found = node.id;
        if (node.isFolder) {
            return std::nullopt;
        }
    }
    return found;
}

std::vector<std::string> pioneerTitlesAt(const std::vector<PioneerPlaylistNode> &tree, const std::string &path)
{
    return titlesAt(tree, path);
}

bool pioneerFolderAt(const std::vector<PioneerPlaylistNode> &tree, const std::string &path)
{
    return folderAt(tree, path);
}

std::optional<PioneerTracksChild> pioneerTracksChildAt(
    SaveContext &ctx, const QString &pioneerRoot, const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
    const std::string &folderPath, const QString &enginePath,
    const std::function<std::vector<std::string>(std::int64_t)> &filesOf)
{
    std::optional<std::int64_t> folderId;
    int spelling = 0;
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        if (spelled == folderPath) {
            ++spelling;
            folderId = node.isFolder ? std::optional<std::int64_t>(node.id) : std::nullopt;
        }
    }
    if (spelling != 1 || !folderId) {
        return std::nullopt;
    }
    const TracksChildren children = tracksChildrenOf(ctx, stickRootOfPioneer(pioneerRoot));
    const domain::PlaylistTracksChild *pair = domain::pairedChildOf(children.pairs, format, *folderId);
    if (!pair) {
        return std::nullopt;
    }
    // What the scan folded (the same test,
    // domain::foldTracksChildMemberships()) is what is written: by its
    // place and its name, or renamed, by its folder's path and its tracks
    // (#392).
    const auto onlyEngine = [&](std::int64_t id) {
        return filesOf && onlyEngineTracksRead(ctx, enginePath, pair->engineId, filesOf(id));
    };
    std::int64_t childId = 0;
    if (pairedChildIn(children.pairs, format, *folderId, pair->engineId, treeNodesOf(tree), onlyEngine, childId)
        != PairedChild::Valid) {
        return std::nullopt;
    }
    for (const auto &node : tree) {
        if (node.id == childId) {
            return PioneerTracksChild{childId, folderPath + "/" + node.name};
        }
    }
    return std::nullopt;
}

PioneerTracksChildPlan planPioneerTracksChild(
    SaveContext &ctx, const QString &pioneerRoot, const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
    const std::string &folderPath, std::int64_t engineId,
    const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
    const std::function<bool(const std::vector<std::string> &)> &onlyEngineFiles, const QString &outcome)
{
    PioneerTracksChildPlan plan;
    std::optional<std::int64_t> folderId;
    int spelling = 0;
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        if (spelled == folderPath) {
            ++spelling;
            folderId = node.isFolder ? std::optional<std::int64_t>(node.id) : std::nullopt;
        }
    }
    if (spelling != 1 || !folderId) {
        return plan;
    }
    const TracksChildren children = tracksChildrenOf(ctx, stickRootOfPioneer(pioneerRoot));
    if (!domain::pairedChildOf(children.pairs, format, *folderId)) {
        return plan;
    }
    const auto onlyEngine = [&](std::int64_t id) { return filesOf && onlyEngineFiles && onlyEngineFiles(filesOf(id)); };
    std::int64_t childId = 0;
    const PairedChild paired =
        pairedChildIn(children.pairs, format, *folderId, engineId, treeNodesOf(tree), onlyEngine, childId);
    const auto nodeOf = [&](std::int64_t id) -> const PioneerPlaylistNode * {
        const auto at = std::find_if(tree.begin(), tree.end(), [&](const auto &n) { return n.id == id; });
        return at == tree.end() ? nullptr : &*at;
    };
    const PioneerPlaylistNode *child = nodeOf(childId);
    const PioneerPlaylistNode *folder = nodeOf(*folderId);
    if (paired == PairedChild::Valid && child) {
        plan.child = PioneerTracksChild{childId, folderPath + "/" + child->name};
    } else if (unsurePairing(children.pairs, format, *folderId, paired, folderPath) && child && folder
               && child->parentId == *folderId && !child->isFolder) {
        plan.refusal = unsureTracksChildText(
            format == "onelibrary" ? QStringLiteral("OneLibrary") : productName(domain::product_names::kRekordbox),
            folderPath, QString::fromStdString(folder->name), child->name,
            domain::playlistTracksChildName(folder->name), filesOf && filesOf(childId).empty(), outcome);
    }
    return plan;
}

std::vector<std::string> pioneerTracksChildFormats(const std::vector<domain::PlaylistAlignment> &alignments,
                                                   const std::vector<std::string> &titles,
                                                   const std::map<std::string, PlaylistPathsRead> &trees)
{
    std::vector<std::string> formats;
    if (titles.empty()) {
        return formats;
    }
    bool engineHoldsPlaylists = false;
    if (const auto engine = trees.find("engine"); engine != trees.end()) {
        engineHoldsPlaylists = std::any_of(engine->second.nodes.begin(), engine->second.nodes.end(), [&](const auto &n) {
            return n.titles.size() > titles.size() && std::equal(titles.begin(), titles.end(), n.titles.begin());
        });
    }
    for (const auto &a : alignments) {
        if (a.format == "engine" || (!a.create && a.format != "onelibrary")) {
            continue;
        }
        const auto tree = trees.find(a.format);
        if (tree == trees.end()) {
            continue;
        }
        const auto node = std::find_if(tree->second.nodes.begin(), tree->second.nodes.end(),
                                       [&](const auto &n) { return n.titles == titles; });
        // Not made: OneLibrary's folder an older build listed tracks
        // against, whose rows go into its "<name> tracks" playlist.
        if (!a.create ? node != tree->second.nodes.end() && node->folder
                      : node != tree->second.nodes.end() ? node->folder : engineHoldsPlaylists) {
            formats.push_back(a.format);
        }
    }
    return formats;
}

QString pioneerTracksChildRefusal(SaveContext &ctx, const QString &pioneerRoot, const std::string &format,
                                  const std::vector<PioneerPlaylistNode> &tree, const std::string &path)
{
    const PioneerPlaylistNode *folder = nullptr;
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        if (spelled == path && node.isFolder) {
            const auto at = std::find_if(tree.begin(), tree.end(), [id = node.id](const auto &n) { return n.id == id; });
            folder = at == tree.end() ? nullptr : &*at;
        }
    }
    if (!folder) {
        return {};
    }
    const std::string name = domain::playlistTracksChildName(folder->name);
    const auto child = std::find_if(tree.begin(), tree.end(),
                                    [&](const auto &n) { return n.parentId == folder->id && n.name == name; });
    if (child == tree.end()) {
        return {};
    }
    const TracksChildren children = tracksChildrenOf(ctx, stickRootOfPioneer(pioneerRoot));
    const domain::PlaylistTracksChild *pair = domain::pairedChildOf(children.pairs, format, folder->id);
    if (pair && pair->childId == child->id && !child->isFolder) {
        return {};
    }
    return QStringLiteral("In %1 the folder \"%2\" already holds a playlist \"%3\" that Seabass did not make, so it "
                          "cannot put the tracks of Engine's \"%2\" there: nothing was changed. Rename that playlist "
                          "in Browse, or in rekordbox and export to the stick again, then run Match Engine again.")
        .arg(format == "onelibrary" ? QStringLiteral("OneLibrary") : productName(domain::product_names::kRekordbox),
             QString::fromStdString(path), QString::fromStdString(name));
}

bool isPioneerTracksChildPath(SaveContext &ctx, const QString &pioneerRoot, const std::string &format,
                              const std::vector<PioneerPlaylistNode> &tree, const std::string &path)
{
    // The node `path` spells, and its parent's path by its parentId: a
    // title may hold a "/", so the path is never cut at one.
    const auto spelled = spelledPaths(tree);
    std::optional<std::int64_t> parentId;
    int spelling = 0;
    for (const auto &[node, at] : spelled) {
        if (at == path) {
            ++spelling;
            parentId = node.parentId;
        }
    }
    if (spelling != 1 || !parentId || *parentId == 0) {
        return false;
    }
    for (const auto &[node, at] : spelled) {
        if (node.id == *parentId) {
            // The named child only, as before #392.
            const auto child = pioneerTracksChildAt(ctx, pioneerRoot, format, tree, at, {}, nullptr);
            return child && child->path == path;
        }
    }
    return false;
}

namespace
{
// #443: two names that look the same: an accent is one letter with its
// letter in the one, and a mark after it in the other.
bool sameButForAccents(const std::string &a, const std::string &b)
{
    return a != b && application::composedPathSpelling(a) == application::composedPathSpelling(b);
}

// #443: a library has several playlists or folders at `path`, so Browse
// changes none of them: which program does, and in what words. Nothing
// where each library has one at most. Which of them is meant shows once
// their names differ, whichever is renamed.
struct SeveralAt
{
    QString libraries;
    QString rename;
};
std::optional<SeveralAt> severalAt(const PairedPlaylists &stick, const std::string &path)
{
    const auto several = [&](const std::vector<PlaylistPathsRead::Node> &nodes) {
        return std::count_if(nodes.begin(), nodes.end(), [&](const auto &node) { return node.path == path; }) > 1;
    };
    const QString rekordbox = productName(domain::product_names::kRekordbox);
    const QString engine = productName(domain::product_names::kEngineDj);
    const auto renameIn = [&](const QString &program) {
        return QStringLiteral("rename one of the playlists \"%1\" in %2 to a name nothing else has")
            .arg(QString::fromStdString(path), program);
    };
    QStringList pioneer;
    if (several(stick.rekordbox)) {
        pioneer << rekordbox;
    }
    if (several(stick.oneLibrary)) {
        pioneer << QStringLiteral("OneLibrary");
    }
    if (!pioneer.isEmpty()) {
        return SeveralAt{pioneer.join(QStringLiteral(" and ")),
                         renameIn(rekordbox) + QStringLiteral(" and export to the stick again")};
    }
    return several(stick.engine) ? std::optional(SeveralAt{engine, renameIn(engine)}) : std::nullopt;
}

// Why Seabass cannot tell (#411), and what the user can do about it.
// `outcome` says what it does not do. What to do depends on what each
// library has: with `stick` the text names it, one step at a time, and in
// Browse only what Browse allows (#420). Without, during a save, it sends
// the user to the check, which has it.
QString unsureTracksChildConflictText(const QString &libraries, const domain::UnsureTracksChild &child,
                                      const QString &outcome, const PairedPlaylists *stick = nullptr)
{
    const QString engine = productName(domain::product_names::kEngineDj);
    const QString list = QString::fromStdString(child.enginePath);
    const QString name = QString::fromStdString(child.childName);
    const QString given = QString::fromStdString(domain::playlistTracksChildName(child.folderName));
    const QString folder = QString::fromStdString(child.folderPath);
    // Engine's playlist where it is now.
    const bool engineMoved = !child.engineNow.empty() && child.engineNow != child.enginePath;
    const QString engineList = engineMoved ? QString::fromStdString(child.engineNow) : list;
    QString why;
    switch (child.why) {
    case domain::TracksChildUnsure::ForeignTracks:
        why = QStringLiteral("it holds tracks that \"%1\" in %2 does not.").arg(list, engine);
        break;
    case domain::TracksChildUnsure::NoTracks:
        why = QStringLiteral("it holds no tracks that would show it.");
        break;
    case domain::TracksChildUnsure::EngineGone:
        why = QStringLiteral("\"%1\" is not in %2, so there is nothing to compare it with.").arg(list, engine);
        break;
    case domain::TracksChildUnsure::Moved:
        why = !engineMoved ? QStringLiteral("the folder was \"%1\" then.").arg(list)
              : folder == list
                  ? QStringLiteral("\"%1\" in %2 is \"%3\" now.").arg(list, engine, engineList)
                  : QStringLiteral("the folder was \"%1\" then, and \"%1\" in %2 is \"%3\" now.").arg(list, engine, engineList);
        break;
    }
    if (!child.engineMaybe.empty()) {
        why += QStringLiteral(" \"%1\" in %2 may be the playlist it was made for, renamed since, or another one.")
                   .arg(QString::fromStdString(child.engineMaybe), engine);
    }
    // The folder alone renamed: the child has the name it was given.
    const std::string suffix = domain::playlistTracksChildName({});
    const QString renamed = child.childName.ends_with(suffix)
                                    && domain::pairedUnderName(child.enginePath,
                                                               child.childName.substr(0, child.childName.size() - suffix.size()))
                                ? QString()
                                : QStringLiteral(", under another name");
    // Its difference has no row of its own: following it would ask the
    // same question.
    const QString twin = !child.engineAtChild
                             ? QString()
                             : QStringLiteral(" %1 also has a playlist \"%2\", %3.")
                                   .arg(engine, QString::fromStdString(child.childPath),
                                        child.engineAtChildDiffers ? QStringLiteral("and its tracks differ")
                                                                   : QStringLiteral("with the same tracks"));
    const QString what = QStringLiteral("In %1 the folder \"%2\" holds \"%3\", the playlist Seabass made for the tracks of "
                                        "\"%4\"%5. Seabass cannot tell it is still that playlist: %6 So %7.%8 ")
                             .arg(libraries, folder, name, list, renamed, why, outcome, twin);
    if (!stick) {
        return what + QStringLiteral("Check the library in Library Health: it says what you can do.");
    }
    if (const auto several = severalAt(*stick, child.childPath)) {
        return what
               + QStringLiteral("There is more than one \"%1\" in %2, and Browse cannot tell which one you mean. First %3. "
                                "Then check the library again: it says what is left to do.")
                     .arg(QString::fromStdString(child.childPath), several->libraries, several->rename);
    }
    const QString own = QStringLiteral("If it is a playlist of your own, move it out of the folder in Browse.");
    // The child's own name, which says it is that playlist.
    const std::string givenPath = child.folderPath + "/" + given.toStdString();
    const auto severalGiven = severalAt(*stick, givenPath);
    const QString toGiven =
        severalGiven ? QStringLiteral("first %1").arg(severalGiven->rename)
        : stick->allowsRename(child.childPath, givenPath)
            ? QStringLiteral("rename \"%1\" to \"%2\" in Browse").arg(name, given)
            : QStringLiteral("first rename the other playlist \"%1\" in Browse to a name nothing else has")
                  .arg(QString::fromStdString(givenPath));
    // One name for the folder and Engine's playlist at `there`. In Engine DJ
    // that works wherever nothing else of Engine's is at the folder's path.
    const auto oneName = [&](const std::string &there) {
        const QString at = QString::fromStdString(there);
        if (child.otherAtFolder) {
            return QStringLiteral("first rename the other \"%1\" in %2 to a name nothing else has").arg(folder, engine);
        }
        // Typed, both are the composed one: only the other can be renamed,
        // and the text says which that is, since they look the same.
        const std::string holder = child.folderPath.substr(0, child.folderPath.size() - child.folderName.size());
        const std::string composed = holder + application::composedPathSpelling(child.folderName);
        if (there.starts_with(holder) && sameButForAccents(child.folderPath.substr(holder.size()), there.substr(holder.size()))) {
            if (child.folderPath != composed && stick->allowsRename(child.folderPath, composed)) {
                return QStringLiteral("first open Rename for the folder \"%1\" in Browse and confirm the name as it is, because "
                                      "its accents are stored in another way than those of \"%2\" in %3")
                    .arg(folder, at, engine);
            }
            if (there != composed && stick->allowsRename(there, composed)) {
                return QStringLiteral("first open Rename for \"%2\" of %3 in Browse and confirm the name as it is, because its "
                                      "accents are stored in another way than those of the folder \"%1\"")
                    .arg(folder, at, engine);
            }
        }
        return stick->joins(child.folderPath, there) && stick->joins(there, child.folderPath)
                   ? QStringLiteral("first give the folder \"%1\" and \"%2\" in %3 the same name in Browse").arg(folder, at, engine)
                   : QStringLiteral("first give \"%2\" the name and place of the folder \"%1\" in %3").arg(folder, at, engine);
    };
    QString next;
    if (!child.engineMaybe.empty()) {
        next = QStringLiteral("If \"%1\" is that playlist, %2. If it is another one, %3. If \"%4\" is a playlist of your own, "
                              "move it out of the folder in Browse.")
                   .arg(QString::fromStdString(child.engineMaybe), oneName(child.engineMaybe), toGiven, name);
        if (child.why == domain::TracksChildUnsure::EngineGone) {
            next += QStringLiteral(" If you want neither, delete it in Browse.");
        }
    } else if (child.why == domain::TracksChildUnsure::EngineGone) {
        next = QStringLiteral("If you want \"%1\" in %2, %3. %4 If you want neither, delete it in Browse.")
                   .arg(list, engine, toGiven, own);
    } else if (child.why == domain::TracksChildUnsure::Moved && engineList != folder) {
        // Under two names the child's own name is not enough: following
        // the folder would make a second playlist beside Engine's.
        next = QStringLiteral("If it is still that playlist, %1. %2").arg(oneName(engineList.toStdString()), own);
    } else {
        next = QStringLiteral("If it is still that playlist, %1. %2").arg(toGiven, own);
    }
    return what + next + QStringLiteral(" Then check the library again: it says what is left to do.");
}

QString pioneerLibraryName(const std::string &format)
{
    return format == "onelibrary" ? QStringLiteral("OneLibrary") : productName(domain::product_names::kRekordbox);
}

// The playlists the conflict stands for: only what its text names, and of
// Engine's playlists only the one paired and the one at the child's path.
// Another's difference stays in its own row.
std::set<std::string> coveredBy(const domain::UnsureTracksChild &child)
{
    std::set<std::string> covers{child.enginePath, child.childPath};
    if (!child.anotherAtFolder) {
        covers.insert(child.folderPath);
    }
    if (child.why == domain::TracksChildUnsure::Moved && !child.engineNow.empty()) {
        covers.insert(child.engineNow);
    }
    return covers;
}
}  // namespace

std::vector<TracksChildConflict> tracksChildConflicts(const std::vector<domain::UnsureTracksChild> &unsure,
                                                      const PairedPlaylists &stick)
{
    const auto pioneerLacks = [&](const std::string &path) {
        return (!stick.rekordbox.empty() && !pioneerHasPlaylist(stick.rekordbox, stick.pairs, "rekordbox", path))
               || (!stick.oneLibrary.empty() && !pioneerHasPlaylist(stick.oneLibrary, stick.pairs, "onelibrary", path));
    };
    const auto engineLacks = [&](const std::string &path) {
        return std::none_of(stick.engine.begin(), stick.engine.end(), [&](const auto &node) { return node.path == path; });
    };
    std::vector<TracksChildConflict> conflicts;
    std::vector<bool> said(unsure.size(), false);
    for (std::size_t i = 0; i < unsure.size(); ++i) {
        if (said[i]) {
            continue;
        }
        const domain::UnsureTracksChild &child = unsure[i];
        // The same in both Pioneer libraries is said once.
        QStringList libraries;
        for (std::size_t j = i; j < unsure.size(); ++j) {
            const domain::UnsureTracksChild &other = unsure[j];
            if (other.enginePath == child.enginePath && other.childPath == child.childPath
                && other.folderPath == child.folderPath && other.why == child.why
                && other.engineAtChildDiffers == child.engineAtChildDiffers && other.engineMaybe == child.engineMaybe
                && other.otherAtFolder == child.otherAtFolder) {
                said[j] = true;
                libraries << pioneerLibraryName(other.format);
            }
        }
        auto conflict = std::find_if(conflicts.begin(), conflicts.end(),
                                     [&](const auto &c) { return c.enginePath == child.enginePath; });
        if (conflict == conflicts.end()) {
            conflicts.push_back({child.enginePath, {}, {}, {}});
            conflict = std::prev(conflicts.end());
        }
        const auto covers = coveredBy(child);
        conflict->covers.insert(covers.begin(), covers.end());
        if (child.anotherAtFolder) {
            conflict->holds.insert(child.folderPath);
        }
        // Perhaps another playlist: its row stays, held (#420).
        if (!child.engineMaybe.empty() && pioneerLacks(child.engineMaybe)) {
            conflict->holds.insert(child.engineMaybe);
        }
        std::copy_if(child.engineInside.begin(), child.engineInside.end(),
                     std::inserter(conflict->holds, conflict->holds.end()), pioneerLacks);
        // Followed, those in the folder would make it in Engine, beside
        // the playlist it is paired with.
        if (!domain::engineAwayFromFolder(child).empty()) {
            const auto &nodes = child.format == "onelibrary" ? stick.oneLibrary : stick.rekordbox;
            for (const auto &folder : nodes) {
                for (const auto &node : nodes) {
                    if (folder.path == child.folderPath && folder.folder && node.titles.size() > folder.titles.size()
                        && std::equal(folder.titles.begin(), folder.titles.end(), node.titles.begin()) && engineLacks(node.path)) {
                        conflict->holds.insert(node.path);
                    }
                }
            }
        }
        conflict->text += (conflict->text.isEmpty() ? QString() : QStringLiteral("\n\n"))
                          + unsureTracksChildConflictText(libraries.join(QStringLiteral(" and ")), child,
                                                          QStringLiteral("it changes neither"), &stick);
    }
    for (auto &conflict : conflicts) {
        std::erase_if(conflict.holds, [&](const auto &path) { return conflict.covers.contains(path); });
    }
    return conflicts;
}

namespace
{
struct JudgedTracksChild
{
    domain::TracksChildVerdict verdict;
    domain::UnsureTracksChild child;
    // Where Engine's playlist with the paired id is, the paired one or not;
    // empty when none has it.
    std::string pairedIdAt;
};

// A playlist of Engine's this save gives other titles, what it holds along.
struct EngineTitlesChange
{
    std::vector<std::string> from;
    std::vector<std::string> to;
    // `titles` as they are once it is done.
    std::vector<std::string> after(std::vector<std::string> titles) const
    {
        if (titles.size() >= from.size() && std::equal(from.begin(), from.end(), titles.begin())) {
            titles.erase(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(from.size()));
            titles.insert(titles.begin(), to.begin(), to.end());
        }
        return titles;
    }
};

// The paired child of `pair`'s folder under another name, judged by the
// scan's rule from the save's files; nothing when it has its name, or is
// not in its folder. With `engineEdit`, Engine's playlists as that leaves
// them.
std::optional<JudgedTracksChild> judgeTracksChildOf(SaveContext &ctx, const std::string &engine,
                                                    const domain::PlaylistTracksChild &pair,
                                                    const std::vector<PioneerPlaylistNode> &tree,
                                                    const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
                                                    const EngineTitlesChange *engineEdit = nullptr)
{
    const auto nodeOf = [&](std::int64_t id) -> const PioneerPlaylistNode * {
        const auto n = std::find_if(tree.begin(), tree.end(), [id](const auto &t) { return t.id == id; });
        return n == tree.end() ? nullptr : &*n;
    };
    const PioneerPlaylistNode *folder = nodeOf(pair.folderId);
    const PioneerPlaylistNode *child = nodeOf(pair.childId);
    if (!folder || !child || child->parentId != folder->id || child->isFolder
        || child->name == domain::playlistTracksChildName(folder->name)) {
        return std::nullopt;
    }
    std::string folderPath;
    std::string childPath;
    for (const auto &[node, at] : spelledPaths(tree)) {
        folderPath = node.id == folder->id ? at : folderPath;
        childPath = node.id == child->id ? at : childPath;
    }
    // Through the save's Engine session when one is open, else from the
    // stick: nothing is opened for writing here.
    FormatWriteSession *session = existingFormatWriteSession(ctx, "engine", engine);
    const std::string root = session ? session->writeRoot() : engine;
    const auto readFor = session ? infrastructure::ReadFor::Writing : infrastructure::ReadFor::Reading;
    std::vector<domain::EngineListAt> lists;
    for (const auto &list : infrastructure::engine::listEnginePlaylists(root)) {
        if (engineEdit && !list.titles.empty()) {
            const auto titles = engineEdit->after(list.titles);
            lists.push_back({list.id, joinedTitles(titles), titles.back(), titles});
        } else {
            lists.push_back({list.id, list.path, list.titles.empty() ? list.path : list.titles.back(), list.titles});
        }
    }
    infrastructure::engine::EngineTrackFileIndex index(root, engine, readFor);
    // Each file once, as the scan counts them.
    std::map<std::string, std::vector<std::int64_t>> byFile;
    for (const std::string &file : filesOf(child->id)) {
        const std::string key = application::normalizedPathKey(file);
        if (!byFile.contains(key)) {
            byFile[key] = file.empty() ? std::vector<std::int64_t>{} : engineIdsOf(ctx, index, file);
        }
    }
    std::vector<std::vector<std::int64_t>> files;
    for (auto &[key, ids] : byFile) {
        files.push_back(std::move(ids));
    }
    std::map<std::int64_t, std::set<std::int64_t>> members;
    const auto membersOf = [&](std::int64_t list) -> const std::set<std::int64_t> & {
        auto in = members.find(list);
        if (in == members.end()) {
            const auto ids = infrastructure::engine::engineTrackIdsInPlaylistById(root, list, readFor);
            in = members.emplace(list, std::set<std::int64_t>(ids.begin(), ids.end())).first;
        }
        return in->second;
    };
    const domain::RenamedTracksChild renamed = domain::renamedTracksChildIn(
        pair, folderPath, childPath, lists, files.size(),
        [&](std::int64_t list, std::size_t track) {
            const auto &in = membersOf(list);
            return std::any_of(files[track].begin(), files[track].end(), [&](std::int64_t id) { return in.contains(id); });
        },
        [&](std::int64_t list) { return membersOf(list).size(); });
    JudgedTracksChild judged;
    judged.verdict = domain::judgeRenamedTracksChild(renamed);
    judged.child = {pair.format, folderPath, folder->name, childPath, child->name, pair.enginePath, judged.verdict.why,
                    renamed.engineNow, renamed.anotherAtFolder, renamed.engineAtChild, renamed.engineAtChildDiffers,
                    renamed.engineMaybe, renamed.engineInside, renamed.otherAtFolder};
    for (const auto &list : lists) {
        judged.pairedIdAt = list.id == pair.engineId ? list.path : judged.pairedIdAt;
    }
    return judged;
}

// A folder of one Pioneer library that this save moves or renames: that
// library's tree as it is and as it will be, and the folder's id with those
// of the folders in it.
struct FolderEdit
{
    std::string format;
    std::vector<PioneerPlaylistNode> before;
    std::vector<PioneerPlaylistNode> after;
    std::set<std::int64_t> folders;
    std::function<std::vector<std::string>(std::int64_t)> filesOf;
};

// #411: of the pairings of those folders, the ones whose child Seabass
// cannot tell, and the Engine path each is to name afterwards. Dropping
// one would settle that unasked, and the child would then pass for a
// playlist of its own. A child is judged where its folder will be, with the
// path the pairing has: not to be told there either, it keeps that path.
// Where nothing would speak for it any more, it would pass for a playlist
// of the user's, so the path is the folder's new one. Not where Engine has
// another playlist there with all of its tracks, which would then pass for
// the paired one while that is elsewhere: the old path stays, and with it
// the question once the folder is moved on.
std::map<std::pair<std::string, std::int64_t>, std::string>
unclearTracksChildren(SaveContext &ctx, const std::string &engine, const domain::PlaylistTracksChildren &pairs,
                      const std::vector<FolderEdit> &edits, const EngineTitlesChange *engineEdit = nullptr)
{
    const auto editOf = [&](const domain::PlaylistTracksChild &pair) -> const FolderEdit * {
        const auto edit = std::find_if(edits.begin(), edits.end(), [&](const FolderEdit &e) {
            return e.format == pair.format && e.folders.contains(pair.folderId);
        });
        return edit == edits.end() ? nullptr : &*edit;
    };
    const auto pathIn = [](const std::vector<PioneerPlaylistNode> &tree, std::int64_t folderId) {
        for (const auto &[node, path] : spelledPaths(tree)) {
            if (node.id == folderId) {
                return path;
            }
        }
        return std::string();
    };
    // With the path it is to name, empty where that stays.
    std::vector<std::pair<const domain::PlaylistTracksChild *, std::string>> found;
    std::map<std::pair<std::string, std::int64_t>, std::string> unclear;
    for (const auto &pair : pairs) {
        const FolderEdit *edit = editOf(pair);
        if (!edit) {
            continue;
        }
        // Whether the folder's path in `tree` would name another playlist
        // of Engine's than the paired one.
        const auto namesAnother = [&](const std::vector<PioneerPlaylistNode> &tree, const EngineTitlesChange *titles) {
            domain::PlaylistTracksChild along = pair;
            along.enginePath = pathIn(tree, pair.folderId);
            const auto judged = judgeTracksChildOf(ctx, engine, along, tree, edit->filesOf, titles);
            return judged && judged->verdict.is == domain::TracksChildIs::Own && !judged->pairedIdAt.empty()
                   && judged->pairedIdAt != along.enginePath;
        };
        const auto now = judgeTracksChildOf(ctx, engine, pair, edit->before, edit->filesOf);
        // Not the user's own for that: its pairing kept the path.
        const bool keptPath = now && now->verdict.is == domain::TracksChildIs::NotOurs && namesAnother(edit->before, nullptr);
        if (now && now->verdict.is == domain::TracksChildIs::NotOurs && !keptPath) {
            continue;
        }
        // Own by its name now, it may be left with the folder's old one.
        const auto there = judgeTracksChildOf(ctx, engine, pair, edit->after, edit->filesOf, engineEdit);
        const bool nothingSaysSo = there && there->verdict.is == domain::TracksChildIs::NotOurs;
        if (nothingSaysSo || keptPath || (now && now->verdict.is == domain::TracksChildIs::Unsure)) {
            const bool goesAlong = nothingSaysSo && !namesAnother(edit->after, engineEdit);
            const std::string to = goesAlong ? pathIn(edit->after, pair.folderId) : std::string();
            found.emplace_back(&pair, to);
            unclear.emplace(std::pair{pair.format, pair.folderId}, to.empty() ? pair.enginePath : to);
        }
    }
    // The folder's child in the other Pioneer library keeps its pairing too,
    // with the same path. Alone without one it would pass for a playlist of
    // its own, and be made a second time beside the unclear child. It is the
    // one paired with the same path. One with only the same id may be another
    // folder's (the two get a new Engine library's ids one by one): it keeps
    // the path it has.
    for (const auto &pair : pairs) {
        if (!editOf(pair) || unclear.contains({pair.format, pair.folderId})) {
            continue;
        }
        for (const auto &[other, to] : found) {
            const bool samePath = other->enginePath == pair.enginePath;
            if (samePath || other->engineId == pair.engineId) {
                std::string &path = unclear.try_emplace({pair.format, pair.folderId}, pair.enginePath).first->second;
                path = samePath && !to.empty() ? to : path;
            }
        }
    }
    return unclear;
}

// #420: of the pairings whose Engine playlist this save renames or moves
// while their folder stays, the ones that keep the path they have. An id
// alone does not say that Engine's playlist is the paired one: where nothing
// would speak for the child any more with the path `nextOf` gives, but
// something does with the old one, the new path would settle the question
// unasked, and the child would pass for a playlist of its own.
std::set<std::pair<std::string, std::int64_t>>
pairingsThatStay(SaveContext &ctx, const std::string &pioneer, const std::string &engine,
                 const domain::PlaylistTracksChildren &pairs, const EngineTitlesChange &engineEdit,
                 const std::function<std::string(const domain::PlaylistTracksChild &)> &nextOf)
{
    std::set<std::pair<std::string, std::int64_t>> stay;
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(pioneer);
    std::optional<infrastructure::rekordbox::PdbRowWriter> rows;
    for (const auto &pair : pairs) {
        domain::PlaylistTracksChild next = pair;
        next.enginePath = nextOf(pair);
        if (next.enginePath.empty() || next.enginePath == pair.enginePath) {
            continue;
        }
        std::vector<PioneerPlaylistNode> tree;
        std::function<std::vector<std::string>(std::int64_t)> filesOf;
        std::error_code ec;
        if (pair.format == "rekordbox" && std::filesystem::exists(pathFromUtf8(exportPdbOf(pioneer)), ec)) {
            if (!rows) {
                // Parsed into memory, never written: with what the save has
                // changed in it so far.
                ctx.landHeldWrites();
                FormatWriteSession *session = existingFormatWriteSession(ctx, "rekordbox", pioneer);
                rows.emplace(exportPdbOf(session ? session->writeRoot() : pioneer));
            }
            tree = pioneerTreeOf(rows->playlistTree());
            filesOf = [&rows, &stickRoot](std::int64_t id) {
                return pdbPlaylistFiles(*rows, stickRoot, static_cast<std::uint32_t>(id));
            };
        } else if (pair.format == "onelibrary"
                   && std::filesystem::exists(
                       pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)), ec)) {
            if (auto *writer = existingOneLibraryWriter(ctx, pioneer)) {
                tree = pioneerTreeOf(writer->playlistTree());
                filesOf = [writer, &stickRoot](std::int64_t id) { return oneLibraryPlaylistFiles(*writer, stickRoot, id); };
            } else {
                tree = pioneerTreeOf(infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer));
                filesOf = [&pioneer](std::int64_t id) {
                    std::vector<std::string> files;
                    for (const auto &track : infrastructure::onelibrary::OneLibraryReader(pioneer).readTracks()) {
                        for (const auto &membership : track.playlists) {
                            if (membership.playlistId != 0 && membership.playlistId == static_cast<std::uint32_t>(id)) {
                                files.push_back(track.filePath);
                            }
                        }
                    }
                    return files;
                };
            }
        } else {
            continue;
        }
        const auto told = [&](const domain::PlaylistTracksChild &as) {
            const auto judged = judgeTracksChildOf(ctx, engine, as, tree, filesOf, &engineEdit);
            return !judged || judged->verdict.is != domain::TracksChildIs::NotOurs;
        };
        if (!told(next) && told(pair)) {
            stay.insert({pair.format, pair.folderId});
        }
    }
    return stay;
}

bool hasEngineDatabase(const std::string &engine)
{
    return !engine.empty() && std::filesystem::exists(pathFromUtf8(engine) / "Database2" / "m.db");
}

QString unsureRenamedChildOf(SaveContext &ctx, const std::string &engine, const domain::PlaylistTracksChildren &pairs,
                             const std::string &format, const std::vector<PioneerPlaylistNode> &tree, std::int64_t folderId,
                             const std::function<std::vector<std::string>(std::int64_t)> &filesOf, const QString &outcome)
{
    const domain::PlaylistTracksChild *pair = domain::pairedChildOf(pairs, format, folderId);
    if (!pair || !hasEngineDatabase(engine)) {
        return {};
    }
    const auto judged = judgeTracksChildOf(ctx, engine, *pair, tree, filesOf);
    return judged && judged->verdict.is == domain::TracksChildIs::Unsure
               ? unsureTracksChildConflictText(pioneerLibraryName(format), judged->child, outcome)
               : QString();
}
}  // namespace

namespace
{
// The folders `node` is in, the innermost first.
std::vector<const PioneerPlaylistNode *> foldersAbove(const std::vector<PioneerPlaylistNode> &tree, const PioneerPlaylistNode &node)
{
    std::vector<const PioneerPlaylistNode *> above;
    for (std::int64_t parent = node.parentId; parent != 0 && above.size() < 64; parent = above.back()->parentId) {
        const auto at = std::find_if(tree.begin(), tree.end(), [parent](const auto &n) { return n.id == parent; });
        if (at == tree.end()) {
            break;
        }
        above.push_back(&*at);
    }
    return above;
}

std::vector<std::string> titlesInTree(const std::vector<PioneerPlaylistNode> &tree, const PioneerPlaylistNode &node)
{
    std::vector<std::string> titles{node.name};
    for (const PioneerPlaylistNode *folder : foldersAbove(tree, node)) {
        titles.insert(titles.begin(), folder->name);
    }
    return titles;
}

// Whether a playlist that reads `path` is in the folder `folderId`.
bool isInFolder(const std::vector<PioneerPlaylistNode> &tree, const std::string &path, std::int64_t folderId)
{
    const auto spelled = spelledPaths(tree);
    return std::any_of(spelled.begin(), spelled.end(), [&](const auto &at) {
        const auto above = at.second == path ? foldersAbove(tree, at.first) : std::vector<const PioneerPlaylistNode *>{};
        return std::any_of(above.begin(), above.end(), [folderId](const auto *folder) { return folder->id == folderId; });
    });
}
}  // namespace

RenamedTracksChildAt renamedTracksChildAt(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                                          const std::string &format, const std::vector<PioneerPlaylistNode> &tree,
                                          const std::string &path,
                                          const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
                                          bool makesInEngine)
{
    const std::string engine = enginePath.toStdString();
    if (!hasEngineDatabase(engine)) {
        return {};
    }
    RenamedTracksChildAt found;
    const TracksChildren children = tracksChildrenOf(ctx, stickRootOfPioneer(pioneerRoot));
    for (const auto &pair : children.pairs) {
        const auto judged = pair.format == format ? judgeTracksChildOf(ctx, engine, pair, tree, filesOf) : std::nullopt;
        if (!judged) {
            continue;
        }
        found.own = found.own || (judged->verdict.is == domain::TracksChildIs::Own && judged->child.childPath == path);
        // The folder's own path always: following a playlist of Engine's
        // there would make a second child, and drop this pairing.
        // One this library has already is only followed, no second is made.
        const auto wouldMakeIt = [&] {
            // In the folder, and in Engine it would go beside the paired one.
            if (makesInEngine && isInFolder(tree, path, pair.folderId)
                && !domain::engineAwayFromFolder(judged->child).empty()) {
                return true;
            }
            const auto &inside = judged->child.engineInside;
            if (judged->child.engineMaybe != path && std::find(inside.begin(), inside.end(), path) == inside.end()) {
                return false;
            }
            std::vector<PlaylistPathsRead::Node> nodes;
            for (const auto &[node, spelled] : spelledPaths(tree)) {
                nodes.push_back({spelled, titlesInTree(tree, node), node.isFolder, node.id});
            }
            return !pioneerHasPlaylist(nodes, children.pairs, format, path);
        };
        if (judged->verdict.is == domain::TracksChildIs::Unsure && found.refusal.isEmpty()
            && (judged->child.folderPath == path || coveredBy(judged->child).contains(path) || wouldMakeIt())) {
            found.refusal = unsureTracksChildConflictText(pioneerLibraryName(format), judged->child,
                                                          QStringLiteral("nothing was changed"));
        }
    }
    return found;
}

namespace
{
std::vector<const PlaylistPathsRead::Node *> nodesAt(const std::vector<PlaylistPathsRead::Node> &nodes, const std::string &path)
{
    std::vector<const PlaylistPathsRead::Node *> found;
    for (const auto &node : nodes) {
        if (node.path == path) {
            found.push_back(&node);
        }
    }
    return found;
}

// The tracks playlist `pair` names in its folder `folder`, or none.
const PlaylistPathsRead::Node *pairedChildNode(const std::vector<PlaylistPathsRead::Node> &nodes,
                                               const domain::PlaylistTracksChild &pair, const PlaylistPathsRead::Node &folder)
{
    const auto child = std::find_if(nodes.begin(), nodes.end(), [&](const auto &node) { return node.id == pair.childId; });
    const bool inside = child != nodes.end() && !child->folder && child->titles.size() == folder.titles.size() + 1
                        && std::equal(folder.titles.begin(), folder.titles.end(), child->titles.begin());
    return inside ? &*child : nullptr;
}

// Whether `from` and `to` are the two names of one playlist: Engine has one
// of them, a Pioneer library has the other as a folder paired with that very
// playlist, whose tracks playlist is there, under its own name or another.
// A library that has Engine's name for it already (#502: renamed in one
// Pioneer library only) has it as the folder of that pairing too. The
// pairing's id does not prove that they belong together; the person who
// gives them one name says so.
bool joinsFolder(const PairedPlaylists &stick, const std::string &from, const std::string &to)
{
    const auto engineFrom = nodesAt(stick.engine, from);
    const auto engineTo = nodesAt(stick.engine, to);
    if (engineFrom.size() + engineTo.size() != 1) {
        return false;
    }
    const std::int64_t engineId = (engineFrom.empty() ? engineTo : engineFrom).front()->id;
    const std::string &folderPath = engineFrom.empty() ? from : to;
    const std::string &enginePath = engineFrom.empty() ? to : from;
    bool apart = false;
    for (const auto &[format, nodes] : {std::pair{std::string("rekordbox"), &stick.rekordbox},
                                        std::pair{std::string("onelibrary"), &stick.oneLibrary}}) {
        const auto folders = nodesAt(*nodes, folderPath);
        const auto agreeing = nodesAt(*nodes, enginePath);
        if (folders.size() + agreeing.size() > 1) {
            return false;
        }
        if (folders.empty() && agreeing.empty()) {
            continue;
        }
        const auto &folder = *(folders.empty() ? agreeing : folders).front();
        const domain::PlaylistTracksChild *pair = folder.folder ? domain::pairedChildOf(stick.pairs, format, folder.id) : nullptr;
        if (!pair || pair->engineId != engineId || !pairedChildNode(*nodes, *pair, folder)) {
            return false;
        }
        apart = apart || !folders.empty();
    }
    return apart;
}

// Whether the one Pioneer library has `from` and the other `to`, each the
// tracks playlist of the same folder, paired with the same playlist.
bool joinsChild(const PairedPlaylists &stick, const std::string &from, const std::string &to)
{
    if (!nodesAt(stick.engine, to).empty()) {
        return false;
    }
    const domain::PlaylistTracksChild *first = nullptr;
    bool hasFrom = false;
    bool hasTo = false;
    for (const auto &[format, nodes] : {std::pair{std::string("rekordbox"), &stick.rekordbox},
                                        std::pair{std::string("onelibrary"), &stick.oneLibrary}}) {
        auto there = nodesAt(*nodes, from);
        const auto named = nodesAt(*nodes, to);
        if (there.size() + named.size() != 1) {
            return false;
        }
        hasFrom = hasFrom || !there.empty();
        hasTo = hasTo || !named.empty();
        const PlaylistPathsRead::Node &child = *(there.empty() ? named : there).front();
        const auto pair = std::find_if(stick.pairs.begin(), stick.pairs.end(), [&](const auto &p) {
            return p.format == format && p.childId == child.id
                   && std::any_of(nodes->begin(), nodes->end(), [&](const auto &folder) {
                          return folder.id == p.folderId && folder.folder && pairedChildNode(*nodes, p, folder) == &child;
                      });
        });
        if (pair == stick.pairs.end() || (first && first->enginePath != pair->enginePath && first->engineId != pair->engineId)) {
            return false;
        }
        first = &*pair;
    }
    return hasFrom && hasTo;
}

// Whether they are one name but for how an accent is stored (#443), each in
// another library.
bool joinsAccents(const PairedPlaylists &stick, const std::string &from, const std::string &to)
{
    if (!sameButForAccents(from, to)) {
        return false;
    }
    bool hasFrom = false;
    bool hasTo = false;
    for (const auto *nodes : {&stick.engine, &stick.rekordbox, &stick.oneLibrary}) {
        const std::size_t there = nodesAt(*nodes, from).size();
        const std::size_t named = nodesAt(*nodes, to).size();
        if (there + named > 1) {
            return false;
        }
        hasFrom = hasFrom || there == 1;
        hasTo = hasTo || named == 1;
    }
    return hasFrom && hasTo;
}
}  // namespace

bool pioneerHasPlaylist(const std::vector<PlaylistPathsRead::Node> &nodes, const domain::PlaylistTracksChildren &pairs,
                        const std::string &format, const std::string &path)
{
    const auto there = nodesAt(nodes, path);
    return std::any_of(there.begin(), there.end(), [&](const auto *node) {
        const domain::PlaylistTracksChild *pair = node->folder ? domain::pairedChildOf(pairs, format, node->id) : nullptr;
        return !node->folder || (pair && pairedChildNode(nodes, *pair, *node));
    });
}

PairedPlaylists PairedPlaylists::read(const QString &pioneerRoot, const QString &enginePath)
{
    PairedPlaylists stick;
    const auto nodesOf = [&](const char *library, const std::string &catalogFile, const std::string &root) {
        std::error_code ec;
        const bool there = std::filesystem::exists(pathFromUtf8(catalogFile), ec);
        if (!ec && !there) {
            return std::vector<PlaylistPathsRead::Node>{};
        }
        PlaylistPathsRead paths;
        if (!ec) {
            paths = playlistPathsIn(library, root);
        }
        if (ec || !paths.error.empty()) {
            stick.unreadable << QString::fromLatin1(library);
            return std::vector<PlaylistPathsRead::Node>{};
        }
        return paths.nodes;
    };
    const std::string engine = enginePath.toStdString();
    if (!engine.empty()) {
        stick.engine = nodesOf("engine", engineDbOf(engine), engine);
    }
    const std::string pioneer = pioneerRoot.toStdString();
    if (!pioneer.empty()) {
        stick.rekordbox = nodesOf("rekordbox", exportPdbOf(pioneer), pioneer);
        stick.oneLibrary = nodesOf("onelibrary", infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), pioneer);
        std::string error;
        stick.pairs = infrastructure::local::readPlaylistTracksChildren(
                          pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneer)), &error)
                          .value_or(domain::PlaylistTracksChildren{});
    }
    return stick;
}

bool PairedPlaylists::joins(const std::string &from, const std::string &to) const
{
    // A rename changes the last title only.
    std::set<std::vector<std::string>> parents;
    for (const auto *nodes : {&engine, &rekordbox, &oneLibrary}) {
        for (const auto &path : {from, to}) {
            for (const auto *node : nodesAt(*nodes, path)) {
                parents.insert({node->titles.begin(), node->titles.end() - 1});
            }
        }
    }
    return unreadable.isEmpty() && parents.size() == 1
           && (joinsFolder(*this, from, to) || joinsChild(*this, from, to) || joinsAccents(*this, from, to));
}

bool PairedPlaylists::allowsRename(const std::string &from, const std::string &to) const
{
    return (nodesAt(engine, to).empty() && nodesAt(rekordbox, to).empty() && nodesAt(oneLibrary, to).empty()) || joins(from, to);
}

std::map<std::string, QString> tracksChildrenFurtherDown(const PairedPlaylists &stick)
{
    // By where the folder and its tracks playlist are: the same in both
    // Pioneer libraries is said once.
    struct Down
    {
        QStringList libraries;
        QString name;
    };
    std::map<std::pair<std::string, std::string>, Down> found;
    for (const auto &pair : stick.pairs) {
        const auto &nodes = pair.format == "onelibrary" ? stick.oneLibrary : stick.rekordbox;
        const auto byId = [&](std::int64_t id) {
            return std::find_if(nodes.begin(), nodes.end(), [id](const auto &node) { return node.id == id; });
        };
        const auto folder = byId(pair.folderId);
        const auto child = byId(pair.childId);
        if (folder == nodes.end() || child == nodes.end() || !folder->folder || child->folder || folder->path != pair.enginePath
            || child->titles.size() < folder->titles.size() + 2
            || !std::equal(folder->titles.begin(), folder->titles.end(), child->titles.begin())
            || child->titles.back() != domain::playlistTracksChildName(folder->titles.back())) {
            continue;
        }
        // Another one in its old place: following Engine is refused there.
        auto place = folder->titles;
        place.push_back(child->titles.back());
        const bool replaced = std::any_of(nodes.begin(), nodes.end(), [&](const auto &node) { return node.titles == place; });
        if (replaced || nodesAt(stick.engine, folder->path).empty() || !nodesAt(stick.engine, child->path).empty()) {
            continue;
        }
        Down &down = found[{folder->path, child->path}];
        down.name = QString::fromStdString(child->titles.back());
        const QString library = pair.format == "onelibrary" ? QStringLiteral("OneLibrary")
                                                            : productName(domain::product_names::kRekordbox);
        if (!down.libraries.contains(library)) {
            down.libraries << library;
        }
    }
    std::map<std::string, QString> held;
    for (const auto &[places, down] : found) {
        const QString folder = QString::fromStdString(places.first);
        const QString text =
            QStringLiteral("In %1 the playlist Seabass made for the tracks of \"%2\" is further down now: \"%3\". Made to "
                           "match, the libraries would have those tracks in two playlists. If it is still that playlist, move it "
                           "back into \"%2\" in Browse. If it is one of your own now, give it another name than \"%4\" in "
                           "Browse. Then check the library again.")
                .arg(down.libraries.join(QStringLiteral(" and ")), folder, QString::fromStdString(places.second), down.name);
        held.emplace(places.first, text);
        held.emplace(places.second, text);
    }
    return held;
}

std::string typedPlaylistName(const std::vector<std::string> &titles, const std::string &name)
{
    const std::string composed = application::composedPathSpelling(name);
    if (titles.size() > 1) {
        const std::string given = domain::playlistTracksChildName(titles[titles.size() - 2]);
        if (application::composedPathSpelling(given) == composed) {
            return given;
        }
    }
    return composed;
}

bool holdsAccents(const std::string &path)
{
    return std::any_of(path.begin(), path.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
}

QString insideMovedPlaylistText(const std::string &moved)
{
    return QStringLiteral("It is inside \"%1\", which is not in the same folder in every library. "
                          "Settle that one first, then check the library again.")
        .arg(QString::fromStdString(moved));
}

QString heldByPlaylistApart(const PlaylistApart &question, const std::string &path)
{
    const QString name = QString::fromStdString(question.name);
    const QString engineList = QString::fromStdString(question.engineList);
    // Its place in one library, or in another (#502 S2).
    if (path == question.engineList) {  // path-ok: compares spelled paths, never splits one
        return QStringLiteral("\"%1\" and Engine DJ's \"%2\" may be one playlist. Settle \"%1\" first, then check the "
                              "library again.")
            .arg(name, engineList);
    }
    if (question.paths.contains(path)) {
        return QStringLiteral("\"%1\" and Engine DJ's \"%2\" may be one playlist. Settle \"%3\" first, then check the "
                              "library again.")
            .arg(QString::fromStdString(path), engineList, name);
    }
    if (!question.inside.contains(path)) {
        return {};
    }
    // The innermost of its places the path is in.
    std::string in = question.name;
    for (const auto &place : question.paths) {
        in = path.starts_with(place + "/") ? place : in;  // path-ok: as above
    }
    return QStringLiteral("It is inside \"%1\", which has another name or folder in another library, or is another playlist "
                          "there. Settle that one first, then check the library again.")
        .arg(QString::fromStdString(in));
}

MovedPlaylistsNow movedPlaylistsNow(const QString &pioneerRoot, const QString &enginePath, application::CancellationToken cancel)
{
    MovedPlaylistsNow now;
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string engine = enginePath.toStdString();
    // Anything but a cancel that stops the reads or the fold (the pairing
    // file, a library's playlists) means it cannot tell.
    try {
        std::vector<domain::PlaylistCatalog> catalogs;
        for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
            const std::string_view f(format);
            const bool there = f == "engine"      ? hasEngineDatabase(engine)
                               : f == "rekordbox" ? std::filesystem::exists(pathFromUtf8(exportPdbOf(pioneer)))
                                                  : infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer);
            if (there) {
                catalogs.push_back({format, LibraryCatalogCache::instance().tracksFor(
                                                format, f == "engine" ? engine : pioneer, LibraryCatalogCache::Detail::Tracks,
                                                application::NullProgressReporter::instance(), cancel)});
            }
        }
        // Folded as the check folds them.
        const std::vector<domain::Track> *engineTracks = nullptr;
        for (const auto &catalog : catalogs) {
            engineTracks = catalog.format == "engine" ? &catalog.tracks : engineTracks;
        }
        std::vector<domain::UnsureTracksChild> unsure;
        for (auto &catalog : catalogs) {
            foldPairedTracksChildren(catalog.tracks, catalog.format, pioneer, engineTracks, engine, &unsure);
        }
        now.moved = movedPlaylists(catalogs, pioneer, engine, unsure, &now.unknown, &now.apart);
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &) {
        now.moved.clear();
        now.apart.clear();
        now.unknown = true;
    }
    return now;
}

QString heldBackFromFollowing(const PairedPlaylists &stick, const std::string &path,
                              const std::function<const MovedPlaylistsNow &()> &movedNow)
{
    // In the check's order: a playlist held back by the tracks playlist is
    // not asked about its accents.
    const auto held = tracksChildrenFurtherDown(stick);
    if (const auto it = held.find(path); it != held.end()) {
        return it->second;
    }
    // Inside a paired folder that is not in the same place in every library:
    // the check's own movedPlaylists(). Asked only where a pairing says the
    // folder and its Engine playlist are apart: the folder it names. Those
    // two themselves as well (#502), followed they are made a second time.
    std::string apart;
    const auto isOrIn = [&path](const std::string &outer) {
        return path == outer || path.starts_with(outer + "/");  // path-ok: compares spelled paths, never splits one
    };
    for (const auto &pair : stick.pairs) {
        const auto &nodes = pair.format == "onelibrary" ? stick.oneLibrary : stick.rekordbox;
        const auto folder = std::find_if(nodes.begin(), nodes.end(), [&](const auto &n) { return n.id == pair.folderId; });
        const auto engine =
            std::find_if(stick.engine.begin(), stick.engine.end(), [&](const auto &n) { return n.id == pair.engineId; });
        if (apart.empty() && folder != nodes.end() && engine != stick.engine.end() && folder->path != engine->path
            && (isOrIn(folder->path) || isOrIn(engine->path))) {
            apart = isOrIn(folder->path) ? folder->path : engine->path;
        }
    }
    if (!apart.empty()) {
        const MovedPlaylistsNow &now = movedNow();
        // Unsure means held (#443): let through, Engine may get a second one.
        if (now.unknown) {
            return QStringLiteral("Seabass could not check whether \"%1\" is in the same folder in every library: a "
                                  "library did not read. Check the library again.")
                .arg(QString::fromStdString(apart));
        }
        for (const MovedPlaylist &moved : now.moved) {
            if (moved.inside.contains(path)) {
                return insideMovedPlaylistText(SettleMovedPlaylistChange::nameOf(moved));
            }
            // Itself, chosen before it was moved: followed by its old place,
            // Engine has none, and the whole save would go back.
            if (moved.paths.contains(path)) {
                return QStringLiteral("\"%1\" is not in the same folder in every library any more. Check the library again: "
                                      "it says where it is.")
                    .arg(QString::fromStdString(path));
            }
        }
        for (const PlaylistApart &other : now.apart) {
            if (const QString held = heldByPlaylistApart(other, path); !held.isEmpty()) {
                return held;
            }
        }
    }
    const auto conflicts = accentConflicts({path}, stick);
    return conflicts.empty() ? QString() : conflicts.front().text;
}

bool mayBeHeldBackFromFollowing(const QString &pioneerRoot, const std::string &path)
{
    if (holdsAccents(path)) {
        return true;
    }
    if (pioneerRoot.isEmpty()) {
        return false;
    }
    std::error_code unknown;
    const bool pairs = std::filesystem::exists(infrastructure::paths::stickPlaylistTracksChildren(pathFromUtf8(
                                                   infrastructure::paths::normalStickRootForCatalogPath(pioneerRoot.toStdString()))),
                                               unknown);
    return pairs || unknown;
}

std::vector<AccentConflict> accentConflicts(const std::vector<std::string> &differing, const PairedPlaylists &stick)
{
    std::vector<AccentConflict> conflicts;
    if (!stick.unreadable.isEmpty()) {
        return conflicts;
    }
    struct Named
    {
        QString library;
        const PlaylistPathsRead::Node *node;
    };
    std::vector<Named> all;
    std::map<std::string, std::vector<const PlaylistPathsRead::Node *>> bySpelling;
    for (const auto &[library, nodes] : {std::pair{productName(domain::product_names::kRekordbox), &stick.rekordbox},
                                         std::pair{QStringLiteral("OneLibrary"), &stick.oneLibrary},
                                         std::pair{productName(domain::product_names::kEngineDj), &stick.engine}}) {
        for (const auto &node : *nodes) {
            if (holdsAccents(node.path)) {
                all.push_back({library, &node});
                bySpelling[application::composedPathSpelling(node.path)].push_back(&node);
            }
        }
    }
    // Per folder and name as it is typed: the first title from the top that
    // is not stored the same, so that a folder is asked about once, and not
    // each playlist in it.
    std::map<std::pair<std::vector<std::string>, std::string>, std::set<std::string>> covers;
    for (const auto &path : differing) {
        const auto alike = holdsAccents(path) ? bySpelling.find(application::composedPathSpelling(path)) : bySpelling.end();
        if (alike == bySpelling.end()) {
            continue;
        }
        for (const auto *node : alike->second) {
            for (const auto *other : alike->second) {
                if (node->path != path || other->path == path || other->titles.size() != node->titles.size()) {
                    continue;
                }
                const auto [mine, theirs] = std::mismatch(node->titles.begin(), node->titles.end(), other->titles.begin());
                if (sameButForAccents(*mine, *theirs)) {
                    covers[{std::vector<std::string>(node->titles.begin(), mine), application::composedPathSpelling(*mine)}].insert(path);
                }
            }
        }
    }
    for (const auto &[place, paths] : covers) {
        const auto &[folders, name] = place;
        // The libraries, by how each stores it.
        std::map<std::string, QStringList> storedIn;
        QStringList twice;
        std::map<QString, std::string> first;
        for (const auto &[library, node] : all) {
            if (node->titles.size() != folders.size() + 1 || !std::equal(folders.begin(), folders.end(), node->titles.begin())
                || application::composedPathSpelling(node->titles.back()) != name) {
                continue;
            }
            const auto [had, isFirst] = first.try_emplace(library, node->path);
            if (!isFirst && had->second != node->path && !twice.contains(library)) {
                twice << library;
            }
            QStringList &libraries = storedIn[node->path];
            if (!libraries.contains(library)) {
                libraries << library;
            }
        }
        std::vector<std::string> titles = folders;
        titles.push_back(name);
        AccentConflict conflict{joinedTitles(titles), paths, {}};
        const QString shown = QString::fromStdString(conflict.path);
        // One Browse cannot rename: its program can.
        std::optional<SeveralAt> several;
        std::string other;
        for (const auto &[path, unused] : storedIn) {
            several = several ? several : severalAt(stick, path);
            other = other.empty() && path != conflict.path ? path : other;
        }
        QString next;
        if (several) {
            next = QStringLiteral("There is more than one in %1, so first %2.").arg(several->libraries, several->rename);
        } else if (!twice.isEmpty()) {
            next = QStringLiteral("%1 %2 it twice, and only you can say which of the two is another library's: give one of "
                                  "them another name in Browse.")
                       .arg(twice.join(QStringLiteral(" and ")), twice.size() > 1 ? QStringLiteral("have") : QStringLiteral("has"));
        } else if (stick.allowsRename(other, conflict.path)) {
            next = QStringLiteral("If they are one and the same, open Rename for the one in %1 in Browse and confirm the name as "
                                  "it is: Seabass then stores it the one way. If they are not, give one of them another name "
                                  "in Browse.")
                       .arg(storedIn[other].join(QStringLiteral(" and ")));
        } else {
            next = QStringLiteral("Give one of them another name in Browse.");
        }
        conflict.text = QStringLiteral("\"%1\" is on the stick under two names that look the same: an accent in them is stored in "
                                       "two ways. Seabass cannot tell whether they are one and the same, so it changes neither. "
                                       "%2 Then check the library again: it says what is left to do.")
                            .arg(shown, next);
        conflicts.push_back(std::move(conflict));
    }
    return conflicts;
}

std::string smartlistsRefusal(int count)
{
    return count == 1 ? std::string("Engine DJ files a smart playlist under it, which would lose its place; move that "
                                    "smart playlist elsewhere in Engine DJ first")
                      : "Engine DJ files " + std::to_string(count)
                            + " smart playlists under it, which would lose their place; move those smart playlists "
                              "elsewhere in Engine DJ first";
}

RenameReach renameReach(const QString &pioneerRoot, const QString &enginePath, const std::string &from, const std::string &to,
                        const std::vector<std::string> &titles, bool folder)
{
    RenameReach reach;
    const auto read = [&](const char *library, const std::string &catalogFile, const std::string &root) {
        std::error_code ec;
        const bool there = std::filesystem::exists(pathFromUtf8(catalogFile), ec);
        if (!ec && !there) {
            return std::vector<PlaylistPathsRead::Node>{};
        }
        PlaylistPathsRead paths;
        if (!ec) {
            paths = playlistPathsIn(library, root);
        }
        if (ec || !paths.error.empty()) {
            reach.unreadable << QString::fromLatin1(library);
            return std::vector<PlaylistPathsRead::Node>{};
        }
        return paths.nodes;
    };
    const std::string engine = enginePath.toStdString();
    const bool accents = sameButForAccents(from, to);
    if (engine.empty() && !folder && !accents) {
        return reach;
    }
    // In any playlist spelled `from`, unless the titles say which; on the
    // Pioneer side only in a folder there (a playlist holds none).
    const auto collect = [&](const std::vector<PlaylistPathsRead::Node> &nodes, bool pioneerSide,
                             std::set<std::string> &spelled) {
        const auto isInside = [&](const PlaylistPathsRead::Node &node) {
            return std::any_of(nodes.begin(), nodes.end(), [&](const PlaylistPathsRead::Node &holder) {
                return holder.path == from && (titles.empty() || holder.titles == titles)
                       && (!pioneerSide || holder.folder) && node.titles.size() > holder.titles.size()
                       && std::equal(holder.titles.begin(), holder.titles.end(), node.titles.begin());
            });
        };
        for (const auto &node : nodes) {
            if (isInside(node)) {
                if (!reach.inside.contains(QString::fromStdString(node.path))) {
                    reach.inside << QString::fromStdString(node.path);
                }
            } else {
                spelled.insert(node.path);
            }
        }
    };
    std::set<std::string> spelled;
    std::vector<PlaylistPathsRead::Node> engineNodes;
    if (!engine.empty()) {
        engineNodes = read("engine", engineDbOf(engine), engine);
        collect(engineNodes, false, spelled);
    }
    const std::string pioneer = pioneerRoot.toStdString();
    domain::PlaylistTracksChildren pairs;
    if (!pioneer.empty() && !engineNodes.empty()) {
        std::string error;
        pairs = infrastructure::local::readPlaylistTracksChildren(
                    pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneer)), &error)
                    .value_or(domain::PlaylistTracksChildren{});
    }
    // Only then can the rename bring a pair together.
    const auto namesPaired = [&](const PlaylistPathsRead::Node &node) {
        return (node.path == from || node.path == to)
               && std::any_of(pairs.begin(), pairs.end(), [&](const auto &p) { return p.engineId == node.id; });
    };
    // The folder's, or its tracks playlist's own name.
    const bool mayJoin = std::any_of(engineNodes.begin(), engineNodes.end(), namesPaired)
                         || (!pairs.empty() && to.ends_with(domain::playlistTracksChildName({}))) || accents;
    if (reach.inside.isEmpty() && !folder && !mayJoin) {
        return reach;
    }
    if (!pioneer.empty()) {
        const std::vector<PlaylistPathsRead::Node> pdbNodes = read("rekordbox", exportPdbOf(pioneer), pioneer);
        const std::vector<PlaylistPathsRead::Node> oneLibraryNodes =
            read("onelibrary", infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), pioneer);
        reach.joinsPaired = mayJoin && PairedPlaylists{engineNodes, pdbNodes, oneLibraryNodes, pairs, reach.unreadable}.joins(from, to);
        if (reach.joinsPaired) {
            // What the one holds is meant to be under the other's name.
            // Each library has one of the two, so nothing in it is taken.
            return reach;
        }
        if (reach.inside.isEmpty() && !folder) {
            return reach;
        }
        for (const auto &nodes : {pdbNodes, oneLibraryNodes}) {
            if (folder) {
                collect(nodes, true, spelled);
            } else {
                for (const auto &node : nodes) {
                    spelled.insert(node.path);
                }
            }
        }
    }
    for (const QString &path : reach.inside) {
        const std::string shown = to + path.toStdString().substr(from.size());
        if (spelled.count(shown) > 0) {
            reach.taken << QString::fromStdString(shown);
        }
    }
    return reach;
}

std::uint32_t pdbMakeFolders(infrastructure::rekordbox::PdbRowWriter &rows, const std::vector<std::string> &titles,
                             bool onlyLook)
{
    std::uint32_t parentId = 0;
    for (std::size_t i = 0; i + 1 < titles.size(); ++i) {
        const std::string path = joinedTitles(std::vector<std::string>(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(i + 1)));
        std::vector<infrastructure::rekordbox::PdbRowWriter::PlaylistTreeNode> here;
        for (const auto &node : rows.playlistTree()) {
            if (node.parentId == parentId && node.name == titles[i]) {
                here.push_back(node);
            }
        }
        if (here.size() > 1) {
            throw std::runtime_error("rekordbox has more than one \"" + path + "\" where a folder would go");
        }
        if (here.empty() && onlyLook) {
            return 0;  // nor is any folder below it there
        }
        if (here.empty()) {
            parentId = rows.createPlaylist(parentId, titles[i], true, std::nullopt, /*titleMayHoldSlash=*/true);
        } else if (!here.front().isFolder) {
            throw std::runtime_error("rekordbox has a playlist \"" + path + "\" where a folder would go");
        } else {
            parentId = here.front().id;
        }
    }
    return parentId;
}

PlaylistTreesRead readPlaylistTrees(const QString &pioneerRoot, const QString &enginePath)
{
    PlaylistTreesRead trees;
    const auto read = [&](const char *library, const std::string &catalogFile, const std::string &root) {
        PlaylistTreesRead::Library one;
        one.name = QString::fromLatin1(library);
        std::error_code ec;
        const bool there = std::filesystem::exists(pathFromUtf8(catalogFile), ec);
        if (!ec && !there) {
            return;
        }
        one.unreadable = static_cast<bool>(ec);
        if (!ec) {
            one.read = playlistPathsIn(library, root);
            one.unreadable = !one.read.error.empty();
        }
        trees.libraries.push_back(std::move(one));
    };
    const std::string pioneer = pioneerRoot.toStdString();
    if (!pioneer.empty()) {
        read("rekordbox", exportPdbOf(pioneer), pioneer);
        read("onelibrary", infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), pioneer);
    }
    const std::string engine = enginePath.toStdString();
    if (!engine.empty()) {
        read("engine", engineDbOf(engine), engine);
    }
    return trees;
}

PlaylistTitlesWhereabouts playlistWhereaboutsByTitles(const QString &pioneerRoot, const QString &enginePath,
                                                      const std::vector<std::string> &titles)
{
    return playlistWhereaboutsByTitlesIn(readPlaylistTrees(pioneerRoot, enginePath), titles);
}

PlaylistTitlesWhereabouts playlistWhereaboutsByTitlesIn(const PlaylistTreesRead &trees,
                                                        const std::vector<std::string> &titles)
{
    PlaylistTitlesWhereabouts where;
    const std::string spelled = joinedTitles(titles);
    for (const PlaylistTreesRead::Library &one : trees.libraries) {
        const QString library = one.name;
        where.onStick << library;
        if (one.unreadable) {
            where.unreadable << library;
            continue;
        }
        const PlaylistPathsRead &read = one.read;
        int count = 0;
        bool folder = false;
        bool holding = false;
        bool shared = false;
        // The titles at the node's level, in the library's own order: two
        // of one there leave an order of that level to a guess. A library
        // that could not be read (returned above, in `unreadable`) is not
        // asked: an order staged over it relies on Save's own check
        // (ReorderPlaylistsChange leaves the level alone everywhere, with a
        // note, when two children share a title).
        std::map<std::string, int> atLevel;
        for (const PlaylistPathsRead::Node &node : read.nodes) {
            if (!titles.empty() && node.titles.size() == titles.size()
                && std::equal(titles.begin(), titles.end() - 1, node.titles.begin())
                && ++atLevel[node.titles.back()] == 2 && !where.levelTwice.count(library)) {
                where.levelTwice[library] = node.titles.back();
            }
            if (node.titles == titles) {
                ++count;
                folder = folder || node.folder;
            } else if (node.path == spelled) {
                shared = true;
            } else if (const auto match = application::comparePlaylistTitles(node.titles, titles);
                       match != application::PlaylistNameMatch::Different) {
                where.lookAlikes.push_back({library, node.path, node.titles,
                                            match == application::PlaylistNameMatch::SameButCapitals, node.folder});
            }
            if (node.titles.size() > titles.size() && std::equal(titles.begin(), titles.end(), node.titles.begin())) {
                holding = true;
            }
        }
        if (count > 0) {
            where.having << library;
        }
        if (count > 1) {
            where.several << library;
        }
        if (count > 0 && folder) {
            where.folders << library;
        }
        if (count > 0 && holding) {
            where.holdingOthers << library;
        }
        if (shared) {
            where.spellingShared << library;
        }
    }
    return where;
}

FolderContents folderContents(const QString &pioneerRoot, const QString &enginePath,
                              const std::vector<std::string> &titles)
{
    FolderContents contents;
    const auto look = [&](const char *library, const std::string &catalogFile, const std::string &root) {
        const QString name = QString::fromLatin1(library);
        std::error_code ec;
        const bool there = std::filesystem::exists(pathFromUtf8(catalogFile), ec);
        if (ec) {
            contents.onStick << name;
            contents.unreadable << name;
            return;
        }
        if (!there) {
            return;
        }
        contents.onStick << name;
        const PlaylistPathsRead read = playlistPathsIn(library, root);
        if (!read.error.empty()) {
            contents.unreadable << name;
            return;
        }
        std::map<std::string, int> spelled;
        for (const PlaylistPathsRead::Node &node : read.nodes) {
            ++spelled[node.path];
        }
        // In the library's own order, which puts a parent before its
        // children; the folder itself first.
        std::vector<const PlaylistPathsRead::Node *> inside;
        for (const PlaylistPathsRead::Node &node : read.nodes) {
            if (node.titles == titles) {
                inside.insert(inside.begin(), &node);
            } else if (node.titles.size() > titles.size()
                       && std::equal(titles.begin(), titles.end(), node.titles.begin())) {
                inside.push_back(&node);
            }
        }
        if (inside.empty() || inside.front()->titles != titles) {
            return;
        }
        contents.having << name;
        for (const PlaylistPathsRead::Node *node : inside) {
            if (spelled[node->path] > 1 && !contents.several.contains(name)) {
                if (contents.severalPath.empty()) {
                    contents.severalPath = node->path;
                }
                contents.several << name;
            }
            auto at = std::find_if(contents.nodes.begin(), contents.nodes.end(),
                                   [&](const FolderContents::Node &n) { return n.titles == node->titles; });
            if (at == contents.nodes.end()) {
                // Under its parent, which every library lists first.
                contents.nodes.push_back({node->path, node->titles, {}, {}, false});
                at = contents.nodes.end() - 1;
            }
            const bool askTracks = name == QLatin1String("engine") && (node->folder || at->playlistIn.isEmpty());
            (node->folder ? at->folderIn : at->playlistIn) << name;
            if (!node->folder && name == QLatin1String("engine")) {
                at->engineLeaf = true;
            }
            if (askTracks) {
                try {
                    // Only a look at the stick, not a save's: its read copy (#110).
                    at->engineTracks = infrastructure::engine::enginePlaylistTracksAtPath(
                                           root, node->path, infrastructure::ReadFor::Reading)
                                       > 0;
                } catch (const std::exception &) {
                    if (!contents.unreadable.contains(name)) {
                        contents.unreadable << name;
                    }
                }
            }
        }
    };
    const std::string pioneer = pioneerRoot.toStdString();
    if (!pioneer.empty()) {
        look("rekordbox", exportPdbOf(pioneer), pioneer);
        look("onelibrary", infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), pioneer);
    }
    const std::string engine = enginePath.toStdString();
    if (!engine.empty()) {
        look("engine", engineDbOf(engine), engine);
    }
    return contents;
}

QStringList folderEntries(const FolderContents &contents)
{
    QStringList entries;
    for (const FolderContents::Node &node : contents.nodes) {
        QStringList folderIn = node.folderIn;
        QStringList playlistIn = node.playlistIn;
        folderIn.sort();
        playlistIn.sort();
        QString entry = QString::fromStdString(node.path) + FolderEntrySeparator + folderIn.join(QLatin1Char(','))
                        + FolderEntrySeparator + playlistIn.join(QLatin1Char(','));
        // A folder's Engine row that lists tracks: deleting the folder
        // would take them along, so one that gains them is a change.
        if (node.engineTracks && !folderIn.isEmpty()) {
            entry += FolderEntrySeparator + FolderEntryEngineTracks;
        }
        entries << entry;
    }
    entries.sort();
    return entries;
}

QString folderDrift(const QStringList &expected, const QStringList &now)
{
    if (expected == now) {
        return {};
    }
    // As lists, not keyed by path: two libraries may spell one path for
    // two nodes (rekordbox's "A" > "B" and OneLibrary's "A/B").
    QStringList added = now;
    QStringList removed;
    for (const QString &entry : expected) {
        if (!added.removeOne(entry)) {
            removed << entry;
        }
    }
    const auto pathOf = [](const QString &entry) { return entry.section(FolderEntrySeparator, 0, 0); };
    const auto pathsOf = [&pathOf](const QStringList &entries) {
        QStringList paths;
        for (const QString &entry : entries) {
            paths << pathOf(entry);
        }
        return paths;
    };
    const QStringList pathsBefore = pathsOf(expected);
    const QStringList pathsNow = pathsOf(now);
    QStringList differences;
    for (const QString &entry : added) {
        const QString path = pathOf(entry);
        const auto before = std::find_if(removed.begin(), removed.end(),
                                         [&](const QString &r) { return pathOf(r) == path; });
        if (before != removed.end()) {
            const bool tracksOnly =
                entry.section(FolderEntrySeparator, 0, 2) == before->section(FolderEntrySeparator, 0, 2);
            const bool tracksNow = !entry.section(FolderEntrySeparator, 3).isEmpty();
            differences << (!tracksOnly ? QStringLiteral("\"%1\" is a folder or a playlist in other libraries than "
                                                         "before")
                                              .arg(path)
                            : tracksNow ? QStringLiteral("Engine DJ's \"%1\" lists tracks of its own now").arg(path)
                                        : QStringLiteral("Engine DJ's \"%1\" no longer lists tracks").arg(path));
            removed.erase(before);
        } else if (!pathsBefore.contains(path)) {
            differences << QStringLiteral("\"%1\" is new in it").arg(path);
        } else {
            differences << QStringLiteral("\"%1\" is in more libraries than before").arg(path);
        }
    }
    for (const QString &entry : removed) {
        const QString path = pathOf(entry);
        differences << (pathsNow.contains(path) ? QStringLiteral("\"%1\" is in fewer libraries than before").arg(path)
                                                : QStringLiteral("\"%1\" is gone from it").arg(path));
    }
    differences.removeDuplicates();
    if (differences.isEmpty()) {
        // Not reached while the lists differ; said all the same.
        return QStringLiteral("what it holds changed");
    }
    constexpr qsizetype Named = 3;
    if (differences.size() > Named) {
        const qsizetype more = differences.size() - Named;
        differences = differences.mid(0, Named);
        differences << QStringLiteral("%1 more %2").arg(more).arg(more == 1 ? "change" : "changes");
    }
    return differences.join(QStringLiteral("; "));
}

QStringList engineRowsAsFolders(QStringList entries)
{
    const QString engineName = QStringLiteral("engine");
    for (QString &entry : entries) {
        QStringList folderIn = entry.section(FolderEntrySeparator, 1, 1).split(u',', Qt::SkipEmptyParts);
        QStringList playlistIn = entry.section(FolderEntrySeparator, 2, 2).split(u',', Qt::SkipEmptyParts);
        const QString tracks = entry.section(FolderEntrySeparator, 3);
        if (playlistIn.removeAll(engineName) > 0 && !folderIn.contains(engineName)) {
            folderIn << engineName;
            folderIn.sort();
        }
        entry = entry.section(FolderEntrySeparator, 0, 0) + FolderEntrySeparator + folderIn.join(QLatin1Char(','))
                + FolderEntrySeparator + playlistIn.join(QLatin1Char(','))
                + (tracks.isEmpty() ? QString() : FolderEntrySeparator + tracks);
    }
    entries.sort();
    return entries;
}

bool onlyItsPlaylistsAreGone(const QStringList &expected, const QStringList &now)
{
    QStringList folders = expected;
    folders.removeIf([](const QString &entry) { return entry.section(FolderEntrySeparator, 1, 1).isEmpty(); });
    return folders.size() < expected.size() && engineRowsAsFolders(folders) == engineRowsAsFolders(now);
}

namespace
{
// Why a folder's delete cannot go ahead on what the stick holds now, as
// a clause for an error; empty when it can. Read once for each half of a
// save, however many of the delete's changes ask. `foldersOnly`: in the
// second half, its playlists deleted by the first, only the folder and
// its subfolders are looked for.
QString folderGuardRefusal(SaveContext &ctx, const FolderDeleteGuard &guard, bool foldersOnly)
{
    const std::string key = "folder-delete-guard:" + std::to_string(reinterpret_cast<std::uintptr_t>(&guard));
    const FolderContents &now = ctx.sharedForWholeSave<FolderContents>(key, [&guard]() {
        return std::make_unique<FolderContents>(folderContents(guard.pioneerRoot, guard.enginePath, guard.titles));
    });
    const auto named = [](const QStringList &libraries) {
        QStringList names;
        for (const QString &l : libraries) {
            names << (l == QLatin1String("onelibrary") ? QStringLiteral("OneLibrary")
                      : l == QLatin1String("engine")   ? QStringLiteral("Engine DJ")
                                                       : l);
        }
        return names.join(QStringLiteral(" and "));
    };
    if (!now.unreadable.isEmpty()) {
        return QStringLiteral("Seabass could not read %1 to check what it holds").arg(named(now.unreadable));
    }
    if (!now.several.isEmpty()) {
        return QStringLiteral("%1 has more than one playlist or folder spelled \"%2\"")
            .arg(named(now.several), QString::fromStdString(now.severalPath));
    }
    QStringList expected = guard.expected;
    QStringList found = folderEntries(now);
    if (foldersOnly) {
        expected.removeIf([&guard](const QString &entry) {
            return !guard.folderPaths.contains(entry.section(FolderEntrySeparator, 0, 0));
        });
        // Engine has no folder type: a folder row emptied by the first half
        // reads as a playlist now. Its row counts as the folder either way
        // here; one listing tracks of its own is refused at the write.
        expected = engineRowsAsFolders(expected);
        found = engineRowsAsFolders(found);
    }
    const QString drift = folderDrift(expected, found);
    return drift.isEmpty() ? QString()
                           : QStringLiteral("it is not as it was when you chose to delete it (%1)").arg(drift);
}

// A node spelled `path` whose name only looks like `asked` (#512): kept in
// lookAlikes, never counted as having it.
void noteLookAlike(PlaylistWhereabouts &where, const char *library, const std::string &asked, const std::string &path,
                   const std::vector<std::string> &titles, bool folder = false)
{
    if (path == asked) {
        return;
    }
    const application::PlaylistNameMatch match = application::comparePlaylistNames(path, asked);
    if (match != application::PlaylistNameMatch::Different) {
        where.lookAlikes.push_back({QString::fromLatin1(library), path, titles,
                                    match == application::PlaylistNameMatch::SameButCapitals, folder});
    }
}

std::string lookAlikeWords(const PlaylistWhereabouts &where, bool capitals, const std::string &except,
                           const std::string &opening, const char *why, const std::string &whatToDo)
{
    const PlaylistWhereabouts::LookAlike *first = nullptr;
    std::vector<std::string> libraries;
    bool otherSpellings = false;
    for (const PlaylistWhereabouts::LookAlike &alike : where.lookAlikes) {
        if (alike.capitalsOnly != capitals || (!except.empty() && alike.path == except)) {
            continue;
        }
        first = first ? first : &alike;
        // The libraries of the one named; others spelled otherwise again
        // are only said to be there.
        if (alike.path != first->path) {
            otherSpellings = true;
            continue;
        }
        const std::string library = domain::catalogDisplayName(alike.library.toStdString());
        if (std::find(libraries.begin(), libraries.end(), library) == libraries.end()) {
            libraries.push_back(library);
        }
    }
    if (!first) {
        return {};
    }
    std::string in;
    for (std::size_t i = 0; i < libraries.size(); ++i) {
        in += (i == 0 ? "" : i + 1 == libraries.size() ? " and " : ", ") + libraries[i];
    }
    return opening + " a playlist or folder \"" + first->path + "\" (in " + in + ")"
           + (otherSpellings ? ", and more spelled other ways" : "") + ": " + why + " " + whatToDo;
}
}  // namespace

std::string sameNameWords(const PlaylistWhereabouts &where, const std::string &whatToDo, const std::string &except,
                          const std::string &opening)
{
    return lookAlikeWords(where, false, except, opening,
                          "it is the same name with its accents stored another way, as a Mac often stores them, so "
                          "a player would show two that look alike.",
                          whatToDo);
}

std::string capitalsOnlyWords(const PlaylistWhereabouts &where, const std::string &whatToDo, const std::string &except,
                              const std::string &opening)
{
    return lookAlikeWords(where, true, except, opening,
                          "only the capitals differ, so a player lists the two side by side.", whatToDo);
}

namespace
{

// Everything playlistWhereabouts() says but the rows of a file.
PlaylistWhereabouts whereaboutsOfPlaylist(const QString &pioneerRoot, const QString &enginePath,
                                          const std::string &playlist)
{
    PlaylistWhereabouts where;
    const auto note = [&](const char *library, int count, bool folder, bool holding) {
        where.onStick << QString::fromLatin1(library);
        if (count > 0) {
            where.having << QString::fromLatin1(library);
        }
        if (count > 1) {
            where.several << QString::fromLatin1(library);
        }
        if (count > 0 && folder) {
            where.folders << QString::fromLatin1(library);
        }
        if (count > 0 && holding) {
            where.holdingOthers << QString::fromLatin1(library);
        }
    };
    const auto unreadable = [&](const char *library) {
        where.onStick << QString::fromLatin1(library);
        where.unreadable << QString::fromLatin1(library);
    };
    // Whether a library's file is there: false when it is not, nothing
    // when even that cannot be told (the error_code overload: the other
    // throws, and this runs on a worker whose caller only counts libraries).
    const auto present = [](const std::string &file) -> std::optional<bool> {
        std::error_code ec;
        const bool there = std::filesystem::exists(pathFromUtf8(file), ec);
        if (ec) {
            return std::nullopt;
        }
        return there;
    };
    const std::string pioneer = pioneerRoot.toStdString();
    if (!pioneer.empty()) {
        if (const auto there = present(exportPdbOf(pioneer)); !there) {
            unreadable("rekordbox");
        } else if (*there) {
            try {
                const infrastructure::rekordbox::PdbRowWriter rows(exportPdbOf(pioneer));
                const int count = static_cast<int>(pdbPlaylistIds(rows, playlist).size());
                note("rekordbox", count, count > 0 && folderAt(rows.playlistTree(), playlist),
                     count > 0 && nodesBelow(rows.playlistTree(), playlist));
                for (const auto &[node, titles] : titleChains(rows.playlistTree())) {
                    noteLookAlike(where, "rekordbox", playlist, joinedTitles(titles), titles, node.isFolder);
                }
                if (count == 1) {
                    where.titles[QStringLiteral("rekordbox")] = titlesAt(rows.playlistTree(), playlist);
                }
            } catch (const std::exception &) {
                unreadable("rekordbox");
            }
        }
    }
    if (!pioneer.empty()) {
        if (const auto there = present(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)); !there) {
            unreadable("onelibrary");
        } else if (*there) {
            try {
                infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
                const int count = writer.playlistCountAtPath(playlist);
                note("onelibrary", count, count > 0 && folderAt(writer.playlistTree(), playlist),
                     count > 0 && nodesBelow(writer.playlistTree(), playlist));
                for (const auto &[node, titles] : titleChains(writer.playlistTree())) {
                    noteLookAlike(where, "onelibrary", playlist, joinedTitles(titles), titles, node.isFolder);
                }
                if (count == 1) {
                    where.titles[QStringLiteral("onelibrary")] = titlesAt(writer.playlistTree(), playlist);
                }
            } catch (const std::exception &) {
                unreadable("onelibrary");
            }
        }
    }
    const std::string engine = enginePath.toStdString();
    if (!engine.empty()) {
        if (const auto there = present(engineDbOf(engine)); !there) {
            unreadable("engine");
        } else if (*there) {
            try {
                // Only a look at the stick, not a save's: one read-only walk
                // (or its read copy, #110) gives the count, the children and
                // the folder marks together; nothing here opens m.db for
                // writing (#360 review).
                int count = 0;
                bool holding = false;
                bool marked = false;
                for (const auto &info : infrastructure::engine::listEnginePlaylists(engine)) {
                    if (info.path == playlist) {
                        ++count;
                        holding = holding || info.hasChildren;
                        marked = marked || (info.folder && !info.hasChildren);
                    }
                    noteLookAlike(where, "engine", playlist, info.path, info.titles);
                }
                const bool tracks = count > 0
                    && infrastructure::engine::enginePlaylistTracksAtPath(engine, playlist,
                                                                          infrastructure::ReadFor::Reading)
                           > 0;
                // A folder Seabass made and that holds neither child nor
                // track yet reads as a folder through its mark (#360): it
                // takes no tracks, like a folder in any other library.
                const bool markedFolder = count == 1 && !holding && !tracks && marked;
                note("engine", count, markedFolder, holding);
                if (count == 1) {
                    for (const auto &info : infrastructure::engine::listEnginePlaylistsInPlayerOrder(engine)) {
                        if (info.path == playlist) {
                            where.titles[QStringLiteral("engine")] = info.titles;
                        }
                    }
                }
                if (tracks) {
                    where.holdingTracks << QStringLiteral("engine");
                }
            } catch (const std::exception &) {
                unreadable("engine");
            }
        }
    }
    return where;
}

// Fills in PlaylistWhereabouts::files for each of `files`.
void lookForFiles(PlaylistWhereabouts &where, const std::string &pioneer, const std::string &engine,
                  const std::vector<std::string> &files)
{
    // Each library opened at the first file, and kept for the others.
    std::optional<infrastructure::rekordbox::PdbRowWriter> pdb;
    std::optional<infrastructure::onelibrary::OneLibraryCueWriter> oneLibrary;
    std::optional<infrastructure::engine::EngineTrackFileIndex> engineFiles;
    // Not asked again for every file once it would not open.
    QStringList notOpened;
    infrastructure::paths::AskWhoseRow ask;
    for (const std::string &file : files) {
        if (where.files.contains(file)) {
            continue;
        }
        // Each file by itself: only the folders listed are kept.
        ask.ofTwoTracks.clear();
        ask.libraryNotRead = false;
        PlaylistWhereabouts::FileRows rows;
        const auto look = [&](const QString &library) {
            bool has = false;
            bool opened = false;
            ask.unsure = false;
            if (notOpened.contains(library)) {
                ask.libraryNotRead = true;
                return;
            }
            try {
                if (library == QLatin1String("rekordbox")) {
                    if (!pdb) {
                        pdb.emplace(exportPdbOf(pioneer));
                    }
                    opened = true;
                    has = !pdb->trackIdsForFile(pioneer, file, &ask).empty();
                } else if (library == QLatin1String("onelibrary")) {
                    if (!oneLibrary) {
                        oneLibrary.emplace(pioneer);
                    }
                    opened = true;
                    has = !oneLibrary->contentIdsForFile(file, ask).empty();
                } else if (library == QLatin1String("engine")) {
                    if (!engineFiles) {
                        engineFiles.emplace(engine, engine, infrastructure::ReadFor::Reading);
                    }
                    opened = true;
                    infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
                    has = !engineFiles->idsForFile(file, spellings, &ask).empty();
                }
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                // No row: not one the add would reach.
            } catch (const std::exception &) {
                // Nor is a library that will not read, but it may list two
                // tracks the others do not show.
                ask.libraryNotRead = true;
                if (!opened) {
                    notOpened << library;
                }
            }
            if (has) {
                rows.withFile << library;
            } else if (ask.unsure) {
                rows.fileNotTold << library;
            }
        };
        std::for_each(where.onStick.begin(), where.onStick.end(), look);
        if (!ask.ofTwoTracks.empty() || ask.libraryNotRead) {
            // Two tracks in one library, or one that may list two: asked
            // again, now that the others' rows are looked at with that
            // known (#479).
            rows = {};
            std::for_each(where.onStick.begin(), where.onStick.end(), look);
        }
        where.files.emplace(file, std::move(rows));
    }
}

}  // namespace

PlaylistWhereabouts playlistWhereabouts(const QString &pioneerRoot, const QString &enginePath, const std::string &playlist,
                                        const std::string &filePath)
{
    PlaylistWhereabouts where = whereaboutsOfPlaylist(pioneerRoot, enginePath, playlist);
    if (!filePath.empty()) {
        lookForFiles(where, pioneerRoot.toStdString(), enginePath.toStdString(), {filePath});
        PlaylistWhereabouts::FileRows &rows = where.files.at(filePath);
        where.withFile = std::move(rows.withFile);
        where.fileNotTold = std::move(rows.fileNotTold);
        where.files.clear();
    }
    return where;
}

PlaylistWhereabouts playlistWhereaboutsOfFiles(const QString &pioneerRoot, const QString &enginePath,
                                               const std::string &playlist, const std::vector<std::string> &files)
{
    PlaylistWhereabouts where = whereaboutsOfPlaylist(pioneerRoot, enginePath, playlist);
    lookForFiles(where, pioneerRoot.toStdString(), enginePath.toStdString(), files);
    return where;
}

PlaylistReach playlistReach(const PlaylistWhereabouts &where, const std::optional<domain::PlaylistPath> &wanted)
{
    PlaylistReach reach;
    reach.path = wanted;
    for (const QString &library : where.having) {
        const auto titles = where.titles.find(library);
        if (wanted && titles != where.titles.end() && titles->second != wanted->titles()) {
            reach.others << library;
        } else if (where.folders.contains(library)) {
            reach.folders << library;
        } else if (where.holdingOthers.contains(library)) {
            reach.holding << library;
        } else {
            reach.libraries << library;
        }
    }
    if (wanted) {
        return reach;
    }
    for (const QString &library : reach.libraries) {
        const auto titles = where.titles.find(library);
        if (titles == where.titles.end()) {
            continue;
        }
        auto theirs = domain::PlaylistPath::of(titles->second);
        if (reach.path && theirs && *theirs != *reach.path) {
            reach.undecided = reach.libraries;
            reach.libraries.clear();
            reach.path.reset();
            return reach;
        }
        if (!reach.path) {
            reach.path = std::move(theirs);
        }
    }
    return reach;
}

PlaylistReach trackEditReach(PlaylistWhereabouts where, const std::optional<domain::PlaylistPath> &wanted)
{
    where.folders.clear();
    where.holdingOthers.clear();
    return playlistReach(where, wanted);
}

PlaylistPathsRead playlistPathsIn(const std::string &catalog, const std::string &path)
{
    PlaylistPathsRead read;
    if (path.empty()) {
        return read;
    }
    // The catalog's own file, and whether it is there at all. "There" is
    // exists(), not is_regular_file(): a folder where the database should
    // be is there and no read can open it, which is "could not read", not
    // a library with no playlists (#159).
    const std::string catalogFile = catalog == "rekordbox" ? exportPdbOf(path)
                                    : catalog == "onelibrary"
                                        ? infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(path)
                                        : engineDbOf(path);
    std::error_code ec;
    if (!std::filesystem::exists(pathFromUtf8(catalogFile), ec)) {
        if (ec) {
            read.error = ec.message();
        }
        return read;  // not on the stick: no playlists, no error
    }
    try {
        const auto take = [&read](const auto &chains) {
            for (const auto &[node, titles] : chains) {
                const std::string spelled = joinedTitles(titles);
                if (!node.isFolder) {
                    read.paths.push_back(spelled);
                }
                read.nodes.push_back({spelled, titles, node.isFolder, static_cast<std::int64_t>(node.id)});
            }
        };
        if (catalog == "rekordbox") {
            const infrastructure::rekordbox::PdbRowWriter rows(exportPdbOf(path));
            take(titleChains(inPlayerOrder(rows.playlistTree(), [](const auto &n) { return static_cast<std::int64_t>(n.sortOrder); })));
        } else if (catalog == "onelibrary") {
            // From a read copy, not a writer on the live file: a writer's
            // open costs a fifth of a second on a stick, and this runs
            // after every save that edited a playlist.
            take(titleChains(inPlayerOrder(infrastructure::onelibrary::oneLibraryPlaylistTree(path),
                                           [](const auto &n) { return static_cast<std::int64_t>(n.sequenceNo); })));
        } else if (catalog == "engine") {
            for (const auto &info : infrastructure::engine::listEnginePlaylistsInPlayerOrder(path)) {
                if (info.myTags) {
                    continue;  // not a playlist of the DJ's (#369)
                }
                if (!info.folder) {
                    read.paths.push_back(info.path);
                }
                read.nodes.push_back({info.path, info.titles, info.folder, info.id});
            }
        }
    } catch (const std::exception &e) {
        read.paths.clear();
        read.nodes.clear();
        read.error = e.what();
    }
    return read;
}

int foldPairedTracksChildren(std::vector<domain::Track> &tracks, const std::string &format,
                             const std::string &pioneerPath, const std::vector<domain::Track> *engineTracks,
                             const std::string &enginePath, std::vector<domain::UnsureTracksChild> *unsure)
{
    if (format == "engine" || pioneerPath.empty()) {
        return 0;
    }
    std::string error;
    const auto pairs = infrastructure::local::readPlaylistTracksChildren(
        pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneerPath)), &error);
    if (!pairs) {
        throw std::runtime_error(
            "Seabass cannot read its list of the playlists that hold an Engine playlist's own tracks "
            "on the Pioneer side (" + error + "), so it left the playlists of this library out: it would take "
            "them for playlists of their own. Restore the file from a backup in Manage Backups, or "
            "remove it to have Seabass start that list again.");
    }
    if (pairs->empty()) {
        return 0;
    }
    // The library's tree, by id: which node a pairing names, and its
    // titles (never cut from a path). For OneLibrary this copies
    // exportLibrary.db, the cost that keeps it off save start; here it
    // runs only when pairings exist and the user started the scan.
    const auto read = playlistPathsIn(format, pioneerPath);
    if (!read.error.empty()) {
        throw std::runtime_error("Seabass cannot read the playlists of " + format + " (" + read.error
                                 + "), so it left the playlists of this library out. Plug the stick in again and scan it "
                                   "once more.");
    }
    std::vector<domain::TracksChildNode> tree;
    tree.reserve(read.nodes.size());
    for (const auto &node : read.nodes) {
        tree.push_back({node.id, node.path, node.titles});
    }
    // Each paired Engine playlist's files, by the key the comparison
    // matches files by.
    std::map<std::string, std::set<std::string>> engineFiles;
    if (engineTracks) {
        std::set<std::string> paired;
        for (const auto &pair : *pairs) {
            paired.insert(pair.enginePath);
        }
        for (const auto &track : *engineTracks) {
            for (const auto &membership : track.playlists) {
                if (paired.contains(membership.name)) {  // path-ok: the pairing records Engine's path
                    engineFiles[membership.name].insert(application::normalizedPathKey(track.filePath));
                }
            }
        }
    }
    const auto inEngine = [&engineFiles](const domain::PlaylistTracksChild &pair, const domain::Track &track) {
        const auto files = engineFiles.find(pair.enginePath);
        return files != engineFiles.end() && files->second.contains(application::normalizedPathKey(track.filePath));
    };
    if (!unsure || !engineTracks || enginePath.empty()) {
        return domain::foldTracksChildMemberships(tracks, format, *pairs, tree, inEngine);
    }
    // #411. Engine's playlists and their files, read only when a renamed
    // child asks.
    std::optional<std::vector<domain::EngineListAt>> lists;
    std::map<std::int64_t, std::set<std::string>> filesById;
    domain::UnsureTracksChildren look;
    look.askEngine = [&](const domain::PlaylistTracksChild &pair, const std::string &folderPath,
                         const std::string &childPath, const std::vector<const domain::Track *> &held) {
        if (!lists) {
            lists.emplace();
            for (const auto &list : infrastructure::engine::listEnginePlaylists(enginePath)) {
                lists->push_back({list.id, list.path, list.titles.empty() ? list.path : list.titles.back(), list.titles});
            }
            for (const auto &track : *engineTracks) {
                for (const auto &membership : track.playlists) {
                    filesById[membership.playlistId].insert(application::normalizedPathKey(track.filePath));
                }
            }
        }
        // Each file once, as the save counts them.
        std::set<std::string> keys;
        for (const domain::Track *track : held) {
            keys.insert(application::normalizedPathKey(track->filePath));
        }
        const std::vector<std::string> files(keys.begin(), keys.end());
        return domain::renamedTracksChildIn(
            pair, folderPath, childPath, *lists, files.size(),
            [&](std::int64_t list, std::size_t track) {
                const auto in = filesById.find(list);
                return in != filesById.end() && in->second.contains(files[track]);
            },
            [&](std::int64_t list) {
                const auto in = filesById.find(list);
                return in == filesById.end() ? std::size_t{0} : in->second.size();
            });
    };
    const int moved = domain::foldTracksChildMemberships(tracks, format, *pairs, tree, inEngine, &look);
    unsure->insert(unsure->end(), look.found.begin(), look.found.end());
    return moved;
}

namespace
{
// The folder a playlist of `titles` goes into in OneLibrary, its id, 0 for
// the top level, as pdbMakeFolders() does for export.pdb.
std::int64_t oneLibraryMakeFolders(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                   const std::vector<std::string> &titles, bool onlyLook = false)
{
    // Each folder above it that OneLibrary lacks, from the top
    // level down; one that is there but is a playlist refuses.
    std::int64_t parent = 0;
    for (std::size_t i = 0; i + 1 < titles.size(); ++i) {
        std::vector<infrastructure::onelibrary::OneLibraryCueWriter::PlaylistNode> here;
        for (const auto &node : writer.playlistTree()) {
            if (node.parentId == parent && node.name == titles[i]) {
                here.push_back(node);
            }
        }
        const std::string path = joinedTitles(
            std::vector<std::string>(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(i + 1)));
        if (here.size() > 1) {
            throw std::runtime_error("OneLibrary has more than one \"" + path + "\" where a folder would go");
        }
        if (here.empty() && onlyLook) {
            return 0;  // nor is any folder below it there
        }
        if (here.empty()) {
            parent = writer.createPlaylistUnder(parent, titles[i], true);
        } else if (!here.front().isFolder) {
            throw std::runtime_error("OneLibrary has a playlist \"" + path + "\" where a folder would go");
        } else {
            parent = here.front().id;
        }
    }
    return parent;
}

// createPlaylistIn's makeFolders: every library finds the playlist, and
// each folder above it, by parent and title, and makes what it lacks. A
// title keeps any "/" it holds, and a node of other titles that reads as
// the same path is another node, left alone (#347).
QStringList createPlaylistByTitlesIn(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                                     const std::vector<std::string> &titles, const QStringList &libraries,
                                     int itemCountHint, const char *label, bool onlyLook)
{
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string spelled = joinedTitles(titles);
    const auto twice = [&](const char *library) {
        return std::runtime_error(std::string(library) + " has more than one playlist titled \"" + spelled
                                  + "\" in one folder");
    };
    QStringList created;
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, itemCountHint, label);
        infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
        const auto there = playlistNodesByTitles(rows.playlistTree(), titles);
        if (there.size() > 1) {
            throw twice("rekordbox");
        }
        if (there.empty() && onlyLook) {
            (void)pdbMakeFolders(rows, titles, /*onlyLook=*/true);
            created << QStringLiteral("rekordbox");
        } else if (there.empty()) {
            rows.createPlaylist(pdbMakeFolders(rows, titles), titles.back(), false, std::nullopt,
                                /*titleMayHoldSlash=*/true);
            rows.endEdit();
            session.noteItemApplied();
            created << QStringLiteral("rekordbox");
        }
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
        auto &writer = sharedOneLibraryWriter(ctx, pioneer);
        const auto tree = writer.playlistTree();
        const auto there = playlistNodesByTitles(tree, titles);
        if (there.size() > 1) {
            throw twice("OneLibrary");
        }
        if (there.empty() && onlyLook) {
            (void)oneLibraryMakeFolders(writer, titles, /*onlyLook=*/true);
            created << QStringLiteral("onelibrary");
        } else if (there.empty()) {
            const std::int64_t parent = oneLibraryMakeFolders(writer, titles);
            writer.createPlaylistUnder(parent, titles.back(), false);
            created << QStringLiteral("onelibrary");
        }
    }
    if (libraries.contains(QStringLiteral("engine"))) {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), itemCountHint, label);
        const auto there = djsEnginePlaylistsByTitles(session, titles);
        if (there.size() > 1) {
            throw twice(productName(domain::product_names::kEngineDj).toUtf8().constData());
        }
        if (there.empty() && onlyLook) {
            // No look at the folders: m.db holds a title once in a folder,
            // and a playlist there takes others below it.
            created << QStringLiteral("engine");
        } else if (there.empty()) {
            createEnginePlaylistMarkingFolders(ctx, enginePath.toStdString(), session.writeRoot(), titles,
                                               /*spellingMayRepeat=*/true, /*folderLast=*/false, label);
            session.noteItemApplied();
            created << QStringLiteral("engine");
        }
    }
    return created;
}
}  // namespace

std::string createRefusalFor(const std::string &playlist, const std::vector<std::string> &titles)
{
    const bool byTitles = !titles.empty() && joinedTitles(titles) == playlist;
    if (byTitles || playlist.find('/') == std::string::npos) { // path-ok: refuses, never cuts
        return {};
    }
    return "\"" + playlist
           + "\" is not created: without its titles Seabass cannot tell a playlist inside a folder from one whose "
             "name holds a \"/\". Open this page again and stage it once more.";
}

namespace
{

// The marks that still match their rows in the library at `writeRoot`
// (a save's scratch copy or the stick itself). A mark whose row is in
// `adoptFor` -- the rows this save just renamed or moved -- follows the
// row to its title and parentListId as they are now. Every other mark must
// still match its row as it was written: a row gone since (an Undo or a
// restored backup went back past it), a row that took the id over, and a row
// that holds entries now (the player put tracks into the marked folder)
// lose theirs. One query for all of the ids.
std::set<infrastructure::local::EngineFolderMark>
marksMatchingRows(const std::string &writeRoot, const std::string &uuid,
                  const std::set<infrastructure::local::EngineFolderMark> &marks,
                  const std::set<std::int64_t> &adoptFor = {})
{
    std::set<infrastructure::local::EngineFolderMark> kept;
    std::vector<std::int64_t> ids;
    for (const auto &mark : marks) {
        if (mark.libraryUuid == uuid) {
            ids.push_back(mark.playlistId);
        }
    }
    const auto rows = infrastructure::engine::enginePlaylistRowsInfoById(writeRoot, ids);
    for (const auto &mark : marks) {
        if (mark.libraryUuid != uuid) {
            continue;
        }
        const auto found = rows.find(mark.playlistId);
        if (found == rows.end() || found->second.entries > 0) {
            continue;
        }
        if (adoptFor.count(mark.playlistId) > 0) {
            kept.insert(infrastructure::local::EngineFolderMark{uuid, mark.playlistId, found->second.parentListId,
                                                               found->second.title});
        } else if (found->second.parentListId == mark.parentListId && found->second.title == mark.title) {
            kept.insert(mark);
        }
    }
    return kept;
}

// The store's place for the Engine library at `enginePath`, or a throw
// saying what is missing, why it matters, and what to do next: a save that
// makes a folder in Engine must be able to write its mark, and one that
// cannot says so instead of reporting the folder done.
EngineMarksLocation engineMarksLocationOrThrow(const std::string &enginePath, const std::string &whatFor)
{
    const auto loc = engineMarksLocation(QString::fromStdString(enginePath));
    if (loc) {
        return *loc;
    }
    // stickRootForCatalogPath() is the catalog's parent_path(), which is
    // empty only for a path without a parent: an Engine library folder
    // always has the stick root above it, so what is missing here is the
    // uuid.
    assert(!infrastructure::paths::stickRootForCatalogPath(enginePath).empty()
           && "an Engine library folder always has a stick root above it");
    throw std::runtime_error(whatFor + ": the Engine library at \"" + enginePath
                             + "\" could not be read for its uuid (Database2/m.db), so the folder mark could not "
                               "be keyed to it. Nothing was saved. Check the library in Library Health, then "
                               "save again.");
}

// Reads the store strictly -- a store that cannot be read is an error here,
// not an empty set, or this write would take its lines for none and lose
// the marks it holds. The error names the folder-marks file as the cause and
// says what to do about it.
std::set<infrastructure::local::EngineFolderMark> readMarksStrict(const EngineMarksLocation &loc,
                                                                const std::string &whatFor)
{
    try {
        return infrastructure::local::readEngineFolderMarks(loc.root, loc.uuid);
    } catch (const infrastructure::local::EngineFolderMarksError &e) {
        throw std::runtime_error(std::string(whatFor) + " was refused because the folder-marks file "
                                 + pathToUtf8(loc.file) + " on the stick could not be read (" + e.what()
                                 + "). Nothing was written. If a newer Seabass wrote that file, update Seabass to a "
                                   "build that reads it; otherwise move the file off the stick, and the empty "
                                   "folders it marked read as playlists after that. Then save again.");
    }
}

// Writes the store through the save's own write: backed up first, an absent
// file noted absent so Undo Last Save removes what the save created, then
// written whole. Throws when the write fails, saying what happened and
// what to do next.
void writeMarksThroughSave(SaveContext &ctx, const EngineMarksLocation &loc,
                           const std::set<infrastructure::local::EngineFolderMark> &marks, const std::string &label,
                           const std::string &whatFor)
{
    ctx.backupOnceRemovable(pathToUtf8(loc.file), label);
    if (!infrastructure::local::writeEngineFolderMarks(loc.root, loc.uuid, marks)) {
        throw std::runtime_error(whatFor + ": the folder was made in Engine, but its mark could not be written to "
                                 + pathToUtf8(loc.file)
                                 + " (the stick may be read-only or full), so after a restart the folder would read "
                                   "as an empty playlist and take tracks. The save goes back whole. Free space on "
                                   "the stick or make it writable, then save again.");
    }
}

}  // namespace

std::int64_t createEnginePlaylistMarkingFolders(SaveContext &ctx, const std::string &enginePath,
                                                 const std::string &writeRoot, const std::vector<std::string> &titles,
                                                 bool spellingMayRepeat, bool folderLast, const std::string &label)
{
    namespace engine = infrastructure::engine;
    namespace local = infrastructure::local;
    const std::string whatFor = "creating \"" + joinedTitles(titles) + "\" in Engine";
    // Which levels of `titles` exist already: an existing row keeps its own
    // meaning (a playlist with entries can hold the new one), so only the
    // levels this call makes are marked as folders.
    std::vector<bool> existed(titles.size(), false);
    for (std::size_t i = 0; i < titles.size(); ++i) {
        const std::vector<std::string> prefix(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(i + 1));
        existed[i] = !engine::enginePlaylistIdsByTitles(writeRoot, prefix).empty();
    }
    // Nothing of the DJ's goes into the playlists of rekordbox's My Tags
    // (#369): the lowest level that is there is where the new one goes.
    for (std::size_t i = titles.size(); i-- > 0;) {
        if (existed[i]) {
            const std::vector<std::string> there(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(i + 1));
            (void)engine::withoutTagLists(enginePath, writeRoot, engine::enginePlaylistIdsByTitles(writeRoot, there),
                                          joinedTitles(there));
            break;
        }
    }
    const EngineMarksLocation loc = engineMarksLocationOrThrow(enginePath, whatFor);
    // Read strictly and prune what no longer matches its row BEFORE the
    // create, inside the save and under the stick lock: a stale mark whose
    // row is gone (a crash before the commit, an older backup restored over
    // m.db) must not survive into a new row that reuses the id with the same
    // title and parent, or the new playlist would read as a folder. A row
    // gone since, one that took its id over, and one that holds tracks now
    // (the player put tracks into the marked folder) lose their marks here,
    // never on a read.
    const std::set<local::EngineFolderMark> raw = readMarksStrict(loc, whatFor);
    std::set<local::EngineFolderMark> marks = marksMatchingRows(writeRoot, loc.uuid, raw);
    const std::int64_t id = engine::createEnginePlaylist(writeRoot, titles, spellingMayRepeat);
    const std::size_t folderLevels = titles.empty() ? 0 : (folderLast ? titles.size() : titles.size() - 1);
    for (std::size_t i = 0; i < folderLevels; ++i) {
        if (existed[i]) {
            continue;
        }
        const std::vector<std::string> prefix(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(i + 1));
        const auto ids = engine::enginePlaylistIdsByTitles(writeRoot, prefix);
        if (ids.size() == 1) {
            // The mark carries the row's title and parentListId as the save
            // left them, so a row that later takes the id over does not
            // match it and is not read as a folder.
            const auto rows = engine::enginePlaylistRowsInfoById(writeRoot, {ids.front()});
            const auto found = rows.find(ids.front());
            if (found != rows.end()) {
                marks.insert(local::EngineFolderMark{loc.uuid, ids.front(), found->second.parentListId,
                                                     found->second.title});
            }
        }
    }
    if (marks != raw) {
        // The store file is a save's own write: backed up first (an
        // absent one noted absent), so Undo Last Save takes the marks back
        // with the rows they name -- or removes the file the save created.
        writeMarksThroughSave(ctx, loc, marks, label, whatFor);
    }
    return id;
}

// After a save renamed or moved Engine playlist rows: the marks that still
// match their rows keep the title and parentListId the save left, so a
// marked folder moved or renamed by this save still reads as a folder, and
// the marks whose rows are gone or hold tracks now are dropped. Inside the
// save, under the stick lock; throws when the store cannot be read or
// written, so the save fails and says so instead of losing a mark quietly.
void refreshEngineFolderMarksAfterTreeEdit(SaveContext &ctx, const std::string &enginePath,
                                            const std::string &writeRoot, const std::string &label,
                                            const std::string &whatFor, const std::set<std::int64_t> &changedIds)
{
    const EngineMarksLocation loc = engineMarksLocationOrThrow(enginePath, whatFor);
    const std::set<infrastructure::local::EngineFolderMark> raw = readMarksStrict(loc, whatFor);
    const std::set<infrastructure::local::EngineFolderMark> marks = marksMatchingRows(writeRoot, loc.uuid, raw, changedIds);
    if (marks != raw) {
        writeMarksThroughSave(ctx, loc, marks, label, whatFor);
    }
}

namespace
{
// Engine's playlist may hold playlists; on the Pioneer side only a folder
// does, and a playlist there is not turned into one (#361).
std::runtime_error parentIsPlaylist(const std::string &library, const std::string &parent, const std::string &name)
{
    return std::runtime_error("\"" + name + "\" was not made: in " + library + " \"" + parent
                              + "\" is a playlist, and a playlist there cannot hold another one. Rename that playlist "
                                "in Browse, or in rekordbox and export to the stick again; Match Engine then makes \""
                              + parent + "\" as a folder.");
}
}  // namespace

QStringList createPlaylistIn(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath,
                             const std::string &playlist, const QStringList &libraries, int itemCountHint,
                             const char *label, const std::vector<std::string> &titles, bool makeFolders,
                             bool onlyLook)
{
    const std::string pioneer = pioneerRoot.toStdString();
    // The titles, when they are given and spell this playlist, tell the
    // name from its folder; a "/" in a title would put the cut in the
    // wrong place (#327).
    const bool byTitles = !titles.empty() && joinedTitles(titles) == playlist;
    // Without them a path holding a "/" may be a playlist inside a folder
    // or one top-level playlist whose name holds the "/": Seabass cannot
    // tell, so it creates neither (#324). Without a "/" it is top-level.
    if (const std::string refusal = createRefusalFor(playlist, titles); !refusal.empty()) {
        throw std::runtime_error(refusal);
    }
    const std::string parent = byTitles ? joinedTitles(std::vector<std::string>(titles.begin(), titles.end() - 1)) : std::string();
    const std::string name = byTitles ? titles.back() : playlist;
    QStringList created;
    if (makeFolders && byTitles) {
        return createPlaylistByTitlesIn(ctx, pioneerRoot, enginePath, titles, libraries, itemCountHint, label, onlyLook);
    }
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, itemCountHint, label);
        infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
        if (!pdbPlaylistId(rows, playlist)) {
            uint32_t parentId = 0;
            if (!parent.empty()) {
                const auto folder = pdbPlaylistId(rows, parent);
                if (!folder) {
                    throw std::runtime_error("rekordbox has no folder \"" + parent + "\" to create \"" + name + "\" in");
                }
                if (!folderAt(rows.playlistTree(), parent)) {
                    throw parentIsPlaylist("rekordbox", parent, name);
                }
                parentId = *folder;
            }
            if (!onlyLook) {
                rows.createPlaylist(parentId, name, false);
                // Where a writer of its own was committed: the edit closed
                // as that commit closed it (PdbRowWriter::endEdit()).
                rows.endEdit();
                session.noteItemApplied();
            }
            created << QStringLiteral("rekordbox");
        }
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
        auto &writer = sharedOneLibraryWriter(ctx, pioneer);
        requireOneOneLibraryPlaylist(writer, playlist);
        if (writer.playlistCountAtPath(playlist) == 0) {
            if (!parent.empty() && writer.playlistCountAtPath(parent) == 1 && !folderAt(writer.playlistTree(), parent)) {
                throw parentIsPlaylist("OneLibrary", parent, name);
            }
            if (!onlyLook) {
                writer.createPlaylist(parent, name, false);
            }
            created << QStringLiteral("onelibrary");
        }
    }
    if (libraries.contains(QStringLiteral("engine"))) {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), itemCountHint, label);
        // Only a path is known for "is anything there already?", so the one
        // playlist spelled so is looked for by its id: none creates, one
        // skips, several throw (twins are refused, nothing is written).
        const bool there = engineListIdOf(session, playlist).has_value();
        if (!there && onlyLook) {
            created << QStringLiteral("engine");
        } else if (!there && byTitles) {
            // Engine builds the folders it lacks, each from its own title
            // as the library this playlist is followed from has it, so a
            // title with a "/" stays one playlist (#327).
            createEnginePlaylistMarkingFolders(ctx, enginePath.toStdString(), session.writeRoot(), titles,
                                               /*spellingMayRepeat=*/false, /*folderLast=*/false, label);
            session.noteItemApplied();
            created << QStringLiteral("engine");
        } else if (!there) {
            // Without the titles, as rekordbox and OneLibrary do: inside a
            // folder that is there, never a chain of folders made out of a
            // "/" in a name (#327: a top-level "A / B" is not the folder
            // "A " holding " B").
            std::vector<std::string> madeTitles;
            if (!parent.empty()) {
                // The folder is found by its id: none is refused here, several
                // by engineListIdOf. Its titles come from that row, so the
                // new playlist goes into the folder the id names even when
                // its spelling also reads as another chain of folders.
                const auto folder = engineListIdOf(session, parent);
                if (!folder) {
                    throw std::runtime_error("Engine has no folder \"" + parent + "\" to create \"" + name + "\" in");
                }
                madeTitles = infrastructure::engine::enginePlaylistTitlesOfId(session.writeRoot(), *folder);
            }
            madeTitles.push_back(name);
            createEnginePlaylistMarkingFolders(ctx, enginePath.toStdString(), session.writeRoot(), madeTitles,
                                               /*spellingMayRepeat=*/false, /*folderLast=*/false, label);
            session.noteItemApplied();
            created << QStringLiteral("engine");
        }
    }
    return created;
}

BackupTarget pioneerTracksChildrenBackup(const QString &pioneerRoot, const char *label)
{
    return tracksChildrenBackup(pioneerRoot, label);
}

std::map<std::string, PioneerTracksChildMade> makePioneerTracksChildren(
    SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath, const std::vector<std::string> &formats,
    const std::vector<std::string> &titles, std::int64_t engineId, const std::set<std::string> &engineFiles,
    const std::function<std::string(const std::string &)> &fileKey, int itemCountHint, const char *label)
{
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string stickRoot = stickRootOfPioneer(pioneerRoot);
    const std::string path = joinedTitles(titles);
    // The folder is what a playlist inside it would go into.
    std::vector<std::string> inside = titles;
    inside.push_back(domain::playlistTracksChildName(titles.back()));
    TracksChildren children = tracksChildrenOf(ctx, stickRoot);
    bool changed = false;
    std::map<std::string, PioneerTracksChildMade> result;
    const auto onlyEngine = [&](const std::vector<std::string> &files) {
        return !files.empty()
               && (std::all_of(files.begin(), files.end(),
                               [&](const std::string &file) { return !file.empty() && engineFiles.contains(fileKey(file)); })
                   || (engineId != 0 && onlyEngineTracksRead(ctx, enginePath, engineId, files)));
    };
    for (const std::string &format : formats) {
        PioneerTracksChildMade &here = result[format];
        QString why;
        std::optional<std::int64_t> child;
        if (format == "rekordbox") {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, format, pioneer, itemCountHint, label);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            const std::uint32_t folderId = pdbMakeFolders(rows, inside);
            child = tracksChildIn(
                children, changed, format, productName(domain::product_names::kRekordbox), folderId, engineId, path,
                treeNodesOf(rows.playlistTree()),
                [&](std::int64_t id) { return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(id)); },
                onlyEngine,
                [&](const std::string &name) -> std::int64_t {
                    here.made = true;
                    return rows.createPlaylist(folderId, name, false, 0, /*titleMayHoldSlash=*/true);
                },
                why, QStringLiteral("nothing was changed"),
                [&] {
                    return unsureRenamedChildOf(ctx, enginePath.toStdString(), children.pairs, format,
                                                pioneerTreeOf(rows.playlistTree()), folderId,
                                                [&](std::int64_t id) {
                                                    return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(id));
                                                },
                                                QStringLiteral("nothing was changed"));
                },
                /*remakeGone=*/true);
            if (here.made) {
                rows.endEdit();
                session.noteItemApplied();
            }
        } else {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            const std::int64_t folderId = oneLibraryMakeFolders(writer, inside);
            child = tracksChildIn(
                children, changed, format, QStringLiteral("OneLibrary"), folderId, engineId, path,
                treeNodesOf(writer.playlistTree()),
                [&](std::int64_t id) { return oneLibraryPlaylistFiles(writer, stickRoot, id); }, onlyEngine,
                [&](const std::string &name) -> std::int64_t {
                    here.made = true;
                    return writer.createPlaylistUnder(folderId, name, false, 0);
                },
                why, QStringLiteral("nothing was changed"),
                [&] {
                    return unsureRenamedChildOf(
                        ctx, enginePath.toStdString(), children.pairs, format, pioneerTreeOf(writer.playlistTree()), folderId,
                        [&](std::int64_t id) { return oneLibraryPlaylistFiles(writer, stickRoot, id); },
                        QStringLiteral("nothing was changed"));
                },
                /*remakeGone=*/true);
        }
        if (!child) {
            throw std::runtime_error(why.toStdString());
        }
        here.id = *child;
    }
    if (changed) {
        stageTracksChildren(ctx, stickRoot, std::move(children.pairs));
    }
    return result;
}

CreatePlaylistChange::CreatePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries,
                                           int itemCountHint)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_libraries(std::move(libraries)), m_itemCountHint(itemCountHint)
{
}

QStringList CreatePlaylistChange::unitKeys() const
{
    return m_unitKey.isEmpty() ? QStringList{id()} : QStringList{id(), m_unitKey};
}

QString CreatePlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("addcue:create-playlist:") + QString::fromStdString(playlist);
}

namespace
{
// "addcue:import:..." for "addcue:...": the id of the track import's
// change, which the playlist editor's for the same playlist never has.
QString importIdOf(const QString &id)
{
    const QString owner = QStringLiteral("addcue:");
    return id.startsWith(owner) ? owner + QStringLiteral("import:") + id.mid(owner.size()) : id;
}
}  // namespace

namespace
{
// #528: the playlists the save's imports are to make, by path. Each is made
// in a library when the first of its tracks goes into it there
// (AddToPlaylistChange::apply()), so that none is left empty by a cancel
// or by tracks left out.
struct PlaylistsToMake
{
    struct One
    {
        QString pioneerRoot;
        QString enginePath;
        std::vector<std::string> folderTitles;
        int itemCountHint = 1;
        QStringList missing;  // the libraries still without it
        QStringList made;
    };
    std::map<std::string, One> byPath;
};
const std::string PlaylistsToMakeKey = "playlist-create:to-make";

PlaylistsToMake::One *playlistToMake(SaveContext &ctx, const std::string &playlist)
{
    auto *all = ctx.sharedForWholeSaveIfPresent<PlaylistsToMake>(PlaylistsToMakeKey);
    if (all == nullptr) {
        return nullptr;
    }
    const auto found = all->byPath.find(playlist);
    return found == all->byPath.end() ? nullptr : &found->second;
}

QStringList missingIn(SaveContext &ctx, const std::string &playlist, const PlaylistsToMake::One &one,
                      const QStringList &libraries)
{
    return createPlaylistIn(ctx, one.pioneerRoot, one.enginePath, playlist, libraries, one.itemCountHint, CreateLabel,
                            one.folderTitles, !one.folderTitles.empty(), /*onlyLook=*/true);
}

// Makes it in `libraries`; one that has it by now is left as it is.
void makeNow(SaveContext &ctx, const std::string &playlist, PlaylistsToMake::One &one, const QStringList &libraries)
{
    const QStringList made =
        createPlaylistIn(ctx, one.pioneerRoot, one.enginePath, playlist, libraries, one.itemCountHint, CreateLabel,
                         one.folderTitles, !one.folderTitles.empty());
    for (const QString &library : libraries) {
        one.missing.removeAll(library);
    }
    one.made << made;
    if (!made.isEmpty()) {
        ctx.log().record("playlist-create: created \"" + playlist + "\" for its first track in "
                         + spokenLibraries(made).toStdString());
    }
}
}  // namespace

QString CreatePlaylistChange::importIdFor(const std::string &playlist)
{
    return importIdOf(idFor(playlist));
}

QString CreatePlaylistChange::id() const
{
    return m_forImport ? importIdOf(idFor(m_playlist)) : idFor(m_playlist);
}

QString CreatePlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString CreatePlaylistChange::description() const
{
    return QStringLiteral("Create the playlist \"%1\"").arg(QString::fromStdString(m_playlist));
}

QString CreatePlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString CreatePlaylistChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString CreatePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString CreatePlaylistChange::verb() const
{
    return QStringLiteral("created");
}

QStringList CreatePlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> CreatePlaylistChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, CreateLabel, /*writesMarks=*/true);
}

namespace
{
// The stick's playlist trees as the save found them, for every playlist
// made only if new (#461): read once per save, however many.
struct TreesForSave
{
    std::map<std::string, PlaylistTreesRead> byLibraries;
};

const PlaylistTreesRead &playlistTreesForSave(SaveContext &ctx, const QString &pioneerRoot, const QString &enginePath)
{
    auto &trees = ctx.sharedForWholeSave<TreesForSave>("create-playlist:trees",
                                                       [] { return std::make_unique<TreesForSave>(); });
    const std::string key = pioneerRoot.toStdString() + '\n' + enginePath.toStdString();
    auto read = trees.byLibraries.find(key);
    if (read == trees.byLibraries.end()) {
        ctx.status(QStringLiteral("Checking the stick's playlists"));
        read = trees.byLibraries.emplace(key, readPlaylistTrees(pioneerRoot, enginePath)).first;
    }
    return read->second;
}
}  // namespace

QString CreatePlaylistChange::notNewNow(SaveContext &ctx, bool stagedStill) const
{
    if (!m_mustBeNew) {
        return {};
    }
    const std::vector<std::string> titles = m_folderTitles.empty() ? std::vector<std::string>{m_playlist} : m_folderTitles;
    const PlaylistTitlesWhereabouts where =
        playlistWhereaboutsByTitlesIn(playlistTreesForSave(ctx, m_pioneerRoot, m_enginePath), titles);
    const QString name = QString::fromStdString(m_playlist);
    // A library not read: the batch waits, and the next Save asks again.
    if (!where.unreadable.isEmpty()) {
        QStringList libraries;
        for (const QString &library : where.unreadable) {
            libraries << QString::fromStdString(domain::catalogDisplayName(library.toStdString()));
        }
        return QStringLiteral("The playlists of %1 could not be read to check that \"%2\" is still a new name on "
                              "the stick, so nothing was written. Check that the stick is connected, then press Save "
                              "again. Your import still waits.")
            .arg(libraries.join(QStringLiteral(", ")), name);
    }
    // A clash: refused before the undo copy, the batch waits still, and the
    // person discards it before the folder is dropped again to answer it.
    const QString again = stagedStill ? QStringLiteral("Press Discard import, then drop the folder again")
                                      : QStringLiteral("Drop the folder again");
    // Its name with the accent stored another way is its name too (#512).
    const bool storedOtherwise = std::any_of(where.lookAlikes.begin(), where.lookAlikes.end(),
                                             [](const PlaylistWhereabouts::LookAlike &alike) { return !alike.capitalsOnly; });
    if (!where.having.isEmpty() || !where.spellingShared.isEmpty() || storedOtherwise) {
        return QStringLiteral("A playlist or folder called \"%1\" is on the stick now, made since the folder was "
                              "looked at, so nothing was written. %2 to choose what happens to it.")
            .arg(name, again);
    }
    return {};
}

QString CreatePlaylistChange::refusalBeforeSave(SaveContext &ctx)
{
    const QString refusal = notNewNow(ctx, true);
    if (!refusal.isEmpty()) {
        ctx.log().record("playlist-create: \"" + m_playlist + "\" refused before the save: " + refusal.toStdString());
    }
    return refusal;
}

void CreatePlaylistChange::beforeSave(SaveContext &ctx)
{
    // Read only: nothing is written before the first change applies. The
    // trees refusalBeforeSave() read, under the same lock of the same save:
    // a guard for a save that did not ask it, not a second look.
    m_notNewRefusal = notNewNow(ctx, false);
    if (!m_notNewRefusal.isEmpty()) {
        ctx.log().record("playlist-create: \"" + m_playlist + "\" refused before writing: " + m_notNewRefusal.toStdString());
    }
}

ChangeOutcome CreatePlaylistChange::apply(SaveContext &ctx)
{
    if (!m_notNewRefusal.isEmpty()) {
        // Before the save's first write, when the import's playlists are
        // staged first; otherwise the whole save goes back all the same.
        return ChangeOutcome::failure(m_notNewRefusal);
    }
    m_saidWhyNotMade = false;
    int created = 0;
    try {
        if (m_forImport) {
            // Looked at now, so that a name it cannot take is refused before
            // a track is written; made with its first track (#528).
            PlaylistsToMake::One one{m_pioneerRoot, m_enginePath, m_folderTitles, m_itemCountHint, {}, {}};
            one.missing = missingIn(ctx, m_playlist, one, m_libraries);
            if (!one.missing.isEmpty()) {
                ctx.sharedForWholeSave<PlaylistsToMake>(PlaylistsToMakeKey,
                                                        [] { return std::make_unique<PlaylistsToMake>(); })
                    .byPath[m_playlist] = std::move(one);
                return ChangeOutcome::success();
            }
        }
        created = static_cast<int>(
            createPlaylistIn(ctx, m_pioneerRoot, m_enginePath, m_playlist, m_libraries, m_itemCountHint, CreateLabel,
                             m_folderTitles, !m_folderTitles.empty())
                .size());
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (created == 0) {
        ctx.log().record("playlist-create: \"" + m_playlist + "\" is in every library already, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-create: created \"" + m_playlist + "\" in " + std::to_string(created) + " libraries");
    return ChangeOutcome::success();
}

PendingChange::AtTheEnd CreatePlaylistChange::atTheEnd(SaveContext &ctx, const QStringList &notReached)
{
    PlaylistsToMake::One *one = m_forImport ? playlistToMake(ctx, m_playlist) : nullptr;
    if (one == nullptr || one->missing.isEmpty()) {
        return one == nullptr || !one->made.isEmpty() ? AtTheEnd::AsApplied : AtTheEnd::Skipped;
    }
    // Tracks of it still wait after a cancel: so does the playlist.
    const QString entries = AddToPlaylistChange::idFor(m_playlist, std::string());
    const QString importEntries = importIdOf(entries);
    if (std::any_of(notReached.begin(), notReached.end(), [&](const QString &id) {
            return id.startsWith(entries) || id.startsWith(importEntries);
        })) {
        ctx.log().record("playlist-create: \"" + m_playlist + "\" waits with its tracks, not made in "
                         + spokenLibraries(one->missing).toStdString());
        return AtTheEnd::StillToDo;
    }
    // Another change of the save may have made it since.
    try {
        one->missing = missingIn(ctx, m_playlist, *one, one->missing);
    } catch (const std::exception &e) {
        ctx.log().record("playlist-create: \"" + m_playlist + "\" could not be looked for again: " + e.what());
    }
    if (one->missing.isEmpty()) {
        return one->made.isEmpty() ? AtTheEnd::Skipped : AtTheEnd::AsApplied;
    }
    const QString name = QString::fromStdString(m_playlist);
    ctx.log().record("playlist-create: \"" + m_playlist + "\" not made in " + spokenLibraries(one->missing).toStdString()
                     + ": none of its tracks went into it there");
    m_saidWhyNotMade = true;
    if (one->made.isEmpty() && one->missing.size() == m_libraries.size()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("The playlist \"%1\" was not made, as it would be empty: none of its tracks could go "
                                     "into it.")
                          .arg(name));
    } else {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("The playlist \"%1\" was not made in %2, as it would be empty there: none of its "
                                     "tracks could go into it.")
                          .arg(name, spokenLibraries(one->missing)));
    }
    return one->made.isEmpty() ? AtTheEnd::LeftAlone : AtTheEnd::AsApplied;
}

DeletePlaylistChange::DeletePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, QStringList libraries,
                                           QString owner, int itemCountHint, std::string label)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_libraries(std::move(libraries)), m_owner(std::move(owner)), m_itemCountHint(itemCountHint),
      m_label(std::move(label))
{
}

QString DeletePlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("addcue:delete-playlist:") + QString::fromStdString(playlist);
}

QString DeletePlaylistChange::id() const
{
    return idFor(m_playlist);
}

QString DeletePlaylistChange::owner() const
{
    return m_owner;
}

QString DeletePlaylistChange::description() const
{
    return QStringLiteral("Delete the playlist \"%1\"").arg(QString::fromStdString(m_playlist));
}

QString DeletePlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString DeletePlaylistChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString DeletePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString DeletePlaylistChange::verb() const
{
    return QStringLiteral("deleted");
}

QStringList DeletePlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> DeletePlaylistChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, m_label.c_str(), /*writesMarks=*/false);
}

void DeletePlaylistChange::beforeSave(SaveContext &ctx)
{
    // Read only: nothing is written before the first change applies.
    m_guardRefusal = m_guard ? folderGuardRefusal(ctx, *m_guard, false) : QString();
}

ChangeOutcome DeletePlaylistChange::apply(SaveContext &ctx)
{
    if (!m_guardRefusal.isEmpty()) {
        // Before the save's first write: the whole half goes back, and the
        // folder's other playlists with it.
        const QString folder = QString::fromStdString(joinedTitles(m_guard->titles));
        ctx.log().record("folder-delete: \"" + folder.toStdString() + "\" refused before writing: "
                         + m_guardRefusal.toStdString());
        return ChangeOutcome::failure(
            QStringLiteral("The folder \"%1\" is not deleted, nothing of it was changed: %2. Keep the folder (its "
                           "menu, Keep this folder), then choose Delete folder again to see what it holds.")
                .arg(folder, m_guardRefusal));
    }
    // "A/B" names two playlists, and each library may have another: without
    // the titles the path would delete both (#324).
    const bool oneReading = m_playlist.find('/') == std::string::npos;  // path-ok: only asks whether it can be two, never splits
    if (!m_path && m_libraries.size() > 1 && !oneReading) {
        ctx.log().record("playlist-delete: \"" + m_playlist + "\" refused before writing: no titles to tell it by");
        return ChangeOutcome::failure(
            QStringLiteral("\"%1\" is not deleted, nothing of it was changed: the save was not told which folders it "
                           "lies in, so it cannot tell it from another playlist that reads the same. Keep the playlist "
                           "(its menu, Keep this playlist), open Browse Library again, then delete it from its row.")
                .arg(QString::fromStdString(m_playlist)));
    }
    addsNotTaken(ctx).deletedPlaylists.insert(m_playlist);
    const std::string pioneer = m_pioneerRoot.toStdString();
    int deleted = 0;
    // Left alone for what the node is there: a folder, or a playlist
    // holding others. Said in the log and in the save's summary.
    std::vector<std::string> leftAlone;
    QStringList folders;
    QStringList holding;
    QStringList others;
    const auto isAnother = [&](const char *library, const std::vector<std::string> &titles) {
        if (!m_path || titles == m_path->titles()) {
            return false;
        }
        leftAlone.push_back(std::string(library) + "'s \"" + m_playlist + "\" is another playlist, of other folders and name");
        others << QString::fromLatin1(library);
        return true;
    };
    try {
        // Engine's playlist is found before any format is written: a throw
        // here (two spelled alike, a broken row) leaves every library as it
        // was, not one deleted and the others not.
        std::optional<std::int64_t> engineListId;
        if (m_libraries.contains(QStringLiteral("engine"))) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, m_label);
            engineListId = engineListIdOf(session, m_playlist);
            if (engineListId && m_path) {
                const auto nodes = infrastructure::engine::listEnginePlaylistsInPlayerOrder(session.writeRoot());
                const auto node = std::find_if(nodes.begin(), nodes.end(),
                                               [&](const auto &info) { return info.path == m_playlist; });
                if (node == nodes.end()) {
                    throw std::runtime_error("Engine's playlist \"" + m_playlist
                                             + "\" is there but not in its playlist list, so nothing of it was "
                                               "deleted. Open this page again, then delete it once more.");
                }
                if (isAnother("engine", node->titles)) {
                    engineListId.reset();
                }
            }
        }
        if (m_libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, m_label);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            if (const auto id = pdbPlaylistId(rows, m_playlist)) {
                if (isAnother("rekordbox", titlesAt(rows.playlistTree(), m_playlist))) {
                    // Left alone, said below.
                } else if (folderAt(rows.playlistTree(), m_playlist)) {
                    leftAlone.push_back("rekordbox's \"" + m_playlist + "\" is a folder, not a playlist");
                    folders << QStringLiteral("rekordbox");
                } else if (rows.deletePlaylist(*id) > 0) {
                    rows.endEdit();
                    session.noteItemApplied();
                    ++deleted;
                }
            }
        }
        if (m_libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), m_label);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            requireOneOneLibraryPlaylist(writer, m_playlist);
            const bool there = writer.playlistCountAtPath(m_playlist) > 0;
            if (there && isAnother("onelibrary", titlesAt(writer.playlistTree(), m_playlist))) {
                // Left alone, said below.
            } else if (there && folderAt(writer.playlistTree(), m_playlist)) {
                leftAlone.push_back("OneLibrary's \"" + m_playlist + "\" is a folder, not a playlist");
                folders << QStringLiteral("onelibrary");
            } else if (writer.deletePlaylist(m_playlist) > 0) {
                ++deleted;
            }
        }
        if (m_libraries.contains(QStringLiteral("engine"))) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, m_label);
            const int there = engineListId ? 1 : 0;
            if (there > 0 && enginePlaylistsBelow(session.writeRoot(), m_playlist)) {
                leftAlone.push_back("Engine's \"" + m_playlist + "\" holds other playlists");
                holding << QStringLiteral("engine");
            } else if (there > 0) {
                // Engine spells it, so the delete must take it: a delete
                // that removed nothing is not "nothing to do" but a save
                // that would say done over a playlist still there (#327).
                if (infrastructure::engine::deleteEnginePlaylistById(session.writeRoot(), *engineListId) <= 0) {
                    throw std::runtime_error("Engine did not delete the playlist \"" + m_playlist + "\"");
                }
                session.noteItemApplied();
                ++deleted;
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-delete: not deleted from \"" + m_playlist + "\" there: " + why);
    }
    const QString name = QString::fromStdString(m_playlist);
    folders = leftAloneIn(folders, m_leftOutFolders);
    holding = leftAloneIn(holding, m_leftOutHolding);
    if (!folders.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not deleted in %2: there it is a folder, not a playlist, and it "
                                     "stays with everything in it.")
                          .arg(name, spokenLibraries(folders)));
    }
    if (!holding.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not deleted in %2: there it holds other playlists, which a delete "
                                     "would take with it. Delete or move those, Save, then delete it again.")
                          .arg(name, spokenLibraries(holding)));
    }
    others = leftAloneIn(others, m_leftOutOthers);
    if (!others.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not deleted in %2: there it is another playlist, with other folders "
                                     "and another name that only read the same, and it stays.")
                          .arg(name, spokenLibraries(others)));
    }
    if (deleted == 0) {
        ctx.log().record("playlist-delete: \"" + m_playlist + "\" is in no library any more, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-delete: deleted \"" + m_playlist + "\" from " + std::to_string(deleted) + " libraries");
    return ChangeOutcome::success();
}

AddToPlaylistChange::AddToPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string filePath,
                                         QString title, QStringList libraries, std::optional<int> toIndex)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_filePath(std::move(filePath)), m_title(std::move(title)), m_libraries(std::move(libraries)), m_toIndex(toIndex)
{
}

QStringList AddToPlaylistChange::unitKeys() const
{
    QStringList keys{id()};
    for (const QString &key : {m_unitKey, m_playlistKey}) {
        if (!key.isEmpty()) {
            keys << key;
        }
    }
    return keys;
}

QString AddToPlaylistChange::idFor(const std::string &playlist, const std::string &filePath)
{
    return QStringLiteral("addcue:add-to-playlist:") + QString::fromStdString(playlist) + PlaylistFileSeparator
           + QString::fromStdString(filePath);
}

QString AddToPlaylistChange::id() const
{
    return m_forImport ? importIdOf(idFor(m_playlist, m_filePath)) : idFor(m_playlist, m_filePath);
}

QString AddToPlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString AddToPlaylistChange::description() const
{
    if (m_toIndex) {
        return QStringLiteral("Add \"%1\" to \"%2\" at position %3")
            .arg(m_title, QString::fromStdString(m_playlist))
            .arg(*m_toIndex + 1);
    }
    return QStringLiteral("Add \"%1\" to \"%2\"").arg(m_title, QString::fromStdString(m_playlist));
}

QString AddToPlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString AddToPlaylistChange::subject() const
{
    return m_title;
}

QString AddToPlaylistChange::unit() const
{
    return QStringLiteral("playlist entries");
}

QString AddToPlaylistChange::verb() const
{
    return QStringLiteral("added");
}

QStringList AddToPlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

const std::vector<std::string> &AddToPlaylistChange::titlesIn(const QString &library) const
{
    const auto own = m_titlesIn.find(library);
    return own == m_titlesIn.end() ? m_titles : own->second;
}

std::string AddToPlaylistChange::playlistIn(const QString &library) const
{
    const auto own = m_titlesIn.find(library);
    return own == m_titlesIn.end() ? m_playlist : joinedTitles(own->second);
}

namespace
{
// #361: rekordbox's playlist tree as the save began, read once for every
// add of the save (each read opens and closes export.pdb).
struct PdbTreeAtStart
{
    std::optional<PlaylistPathsRead> read;
};

// Whether an add may write the pairing of a folder's "<name> tracks"
// playlist, so lists the pairing file in its undo copy. Only an add with
// Engine to a path that is a folder in a Pioneer library can write it; a
// plain playlist there never does, so its undo copy (and the hashing of
// it) is left out. The look is at rekordbox's export.pdb, opened
// directly: OneLibrary's exportLibrary.db is read through a copy of the
// whole file, too much for every save's start. Without rekordbox, where
// the path is not there yet (made by this same save) or export.pdb
// cannot be read, the file is listed all the same. apply() pairs nothing
// where this said no (a OneLibrary tree that differs from rekordbox's).
bool addMayPair(SaveContext &ctx, const QStringList &libraries, const QString &pioneerRoot,
                const std::string &playlist, const std::vector<std::string> &titles)
{
    if (!libraries.contains(QStringLiteral("engine"))) {
        return false;
    }
    if (!libraries.contains(QStringLiteral("rekordbox"))) {
        return libraries.contains(QStringLiteral("onelibrary"));
    }
    PdbTreeAtStart &tree = ctx.sharedForWholeSave<PdbTreeAtStart>(
        "playlist-tracks-child:pdb-tree:" + pioneerRoot.toStdString(),
        [] { return std::make_unique<PdbTreeAtStart>(); });
    if (!tree.read) {
        PlaylistPathsRead read;
        try {
            read = playlistPathsIn("rekordbox", pioneerRoot.toStdString());
        } catch (const std::exception &e) {
            read.error = e.what();
        }
        tree.read = std::move(read);
    }
    if (!tree.read->error.empty()) {
        return true;
    }
    bool found = false;
    for (const PlaylistPathsRead::Node &node : tree.read->nodes) {
        if (titles.empty() ? node.path == playlist : node.titles == titles) {
            if (node.folder) {
                return true;
            }
            found = true;
        }
    }
    return !found;
}
}

std::vector<BackupTarget> AddToPlaylistChange::filesToBackup(SaveContext &ctx) const
{
    auto targets = backupsFor(m_libraries, m_pioneerRoot, m_enginePath, AddLabel, /*writesMarks=*/false);
    // #361: the pairing file, which this add may write first: Undo
    // removes it again.
    if (addMayPair(ctx, m_libraries, m_pioneerRoot, playlistIn(QStringLiteral("rekordbox")),
                   titlesIn(QStringLiteral("rekordbox")))) {
        targets.push_back(tracksChildrenBackup(m_pioneerRoot, AddLabel));
    }
    return targets;
}

namespace
{
// `libraries` less those where the path is another playlist than `only`
// names, by the stick as the save has it now. Those are said in the log and
// the save's summary. Throws when a library cannot be read, and when
// `only` names no titles and the libraries hold different playlists at the
// path: which is meant is not known then (#324).
QStringList onlyWhereItIs(SaveContext &ctx, const QString &changeId, const QStringList &libraries,
                          const QString &pioneerRoot, const QString &enginePath, const std::string &playlist,
                          const OnlyPlaylist &only, const std::string &label)
{
    QStringList others;
    // Without a "/" the path is one title: nothing else reads the same.
    const bool oneReading = playlist.find('/') == std::string::npos;  // path-ok: only asks whether it can be two, never splits
    if (!oneReading && (only.path || libraries.size() > 1)) {
        const std::string pioneer = pioneerRoot.toStdString();
        std::vector<std::string> titles = only.path ? only.path->titles() : std::vector<std::string>{};
        // Titles of the node there; none when there is none. Told none to
        // look for, the first library's are what the others must have too.
        const auto check = [&](const char *library, const std::vector<std::string> &there) {
            if (there.empty() || there == titles) {
                return;
            }
            if (only.path) {
                others << QString::fromLatin1(library);
            } else if (titles.empty()) {
                titles = there;
            } else {
                ctx.log().record("playlist-edit: \"" + playlist
                                 + "\" refused before writing: no titles to tell it by, and the libraries have different ones");
                throw std::runtime_error("\"" + playlist
                                         + "\" is not changed: the save was not told which folders it lies in, and the "
                                           "libraries have different playlists that read the same. Take this edit back, "
                                           "open Browse Library again, then make it again from the playlist's row.");
            }
        };
        if (libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, label);
            check("rekordbox", titlesAt(sharedPdbRows(ctx, session).playlistTree(), playlist));
        }
        if (libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
            check("onelibrary", titlesAt(sharedOneLibraryWriter(ctx, pioneer).playlistTree(), playlist));
        }
        if (libraries.contains(QStringLiteral("engine"))) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), 1, label);
            const auto id = engineListIdOf(session, playlist);
            if (id && !only.path) {
                for (const auto &node : infrastructure::engine::listEnginePlaylists(session.writeRoot())) {
                    if (node.path == playlist) {
                        check("engine", node.titles);
                    }
                }
            } else if (id) {
                const auto ours = djsEnginePlaylistsByTitles(session, titles);
                if (std::find(ours.begin(), ours.end(), *id) == ours.end()) {
                    others << QStringLiteral("engine");
                }
            }
        }
    }
    QStringList reached;
    for (const QString &library : libraries) {
        if (!others.contains(library)) {
            reached << library;
        }
    }
    others = leftAloneIn(others, only.others);
    if (!others.isEmpty()) {
        ctx.log().record("playlist-edit: \"" + playlist + "\" is another playlist in "
                         + spokenLibraries(others).toStdString() + ", left as it is there");
        noteLeftAlone(ctx, changeId,
                      QStringLiteral("\"%1\" was left as it is in %2: there it is another playlist, with other folders "
                                     "and another name that only read the same.")
                          .arg(QString::fromStdString(playlist), spokenLibraries(others)));
    }
    return reached;
}
}  // namespace

namespace
{
// The playlist at `playlist` in each of `libraries` put into the order it
// has in `shownIn`, the one it was edited in, as the save has it by now: a
// move alone leaves orders that differed before different. A library keeps
// the tracks it holds (domain::orderFollowing). One that cannot be put in
// order is left as it is, and the save's summary says so. Returns how many
// libraries were written.
int followShownOrder(SaveContext &ctx, const QString &changeId, const QString &shownIn, const QStringList &libraries, const QString &pioneerRoot,
                     const QString &enginePath, const std::string &playlist, const char *label)
{
    // Another edit of the playlist is still to come in this save: that one
    // writes the order.
    if (shownIn.isEmpty() || !ctx.ordersPlaylist(changeId) || libraries.size() < 2) {
        return 0;
    }
    if (!libraries.contains(shownIn)) {
        ctx.log().record(std::string(label) + ": \"" + playlist + "\" was edited in " + shownIn.toStdString()
                         + ", which this edit does not reach, so each library keeps its order");
        return 0;
    }
    const auto note = [&](const QString &text) {
        ctx.log().record(std::string(label) + ": " + text.toStdString());
        if (!ctx.summaryNotes().contains(text)) {
            ctx.addSummaryNote(text);
        }
    };
    const std::string pioneer = pioneerRoot.toStdString();
    const std::string stickRoot = ctx.stickRoot();
    // An entry whose file is not known is like no other.
    const auto keysOf = [](const std::vector<std::string> &files, const char *library) {
        std::vector<std::string> keys;
        for (const std::string &file : files) {
            keys.push_back(file.empty() ? std::string("?") + library + std::to_string(keys.size())
                                        : application::normalizedPathKey(file));
        }
        return keys;
    };
    std::map<QString, std::vector<std::string>> keys;
    std::vector<std::string> files;

    FormatWriteSession *pdbSession = nullptr;
    std::optional<std::uint32_t> pdbList;
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        pdbSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, label);
        infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, *pdbSession);
        pdbList = pdbPlaylistId(rows, playlist);
        if (pdbList && !folderAt(rows.playlistTree(), playlist)) {
            files = pdbPlaylistFiles(rows, stickRoot, *pdbList);
            keys[QStringLiteral("rekordbox")] = keysOf(files, "rekordbox");
        }
    }
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
    std::optional<std::int64_t> oneLibraryList;
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), label);
        oneLibrary = &sharedOneLibraryWriter(ctx, pioneer);
        requireOneOneLibraryPlaylist(*oneLibrary, playlist);
        const auto tree = oneLibrary->playlistTree();
        for (const auto &[node, spelled] : spelledPaths(tree)) {
            if (spelled == playlist && !node.isFolder) {
                oneLibraryList = node.id;
            }
        }
        if (oneLibraryList) {
            const auto held = oneLibraryPlaylistFiles(*oneLibrary, stickRoot, *oneLibraryList);
            files.insert(files.end(), held.begin(), held.end());
            keys[QStringLiteral("onelibrary")] = keysOf(held, "onelibrary");
        }
    }
    FormatWriteSession *engineSession = nullptr;
    std::optional<std::int64_t> engineList;
    std::vector<std::int64_t> engineTracks;
    if (libraries.contains(QStringLiteral("engine"))) {
        engineSession = &sharedFormatWriteSession(ctx, "engine", enginePath.toStdString(), 1, label);
        engineList = engineListIdOf(*engineSession, playlist);
        if (engineList) {
            try {
                engineTracks = infrastructure::engine::engineTrackIdsInPlaylistById(engineSession->writeRoot(), *engineList);
            } catch (const std::exception &e) {
                // The edit itself may not have touched Engine: it stands.
                ctx.log().record(std::string(label) + ": " + e.what());
                note(QStringLiteral("\"%1\" was not put in the same order in every library: its tracks in Engine DJ "
                                    "could not be read. The log says why. Open the playlist in Engine DJ to see "
                                    "whether it is whole there, then edit it here again.")
                         .arg(QString::fromStdString(playlist)));
                engineList.reset();
            }
        }
        if (engineList) {
            // Engine's rows by the files the other two list: a track they
            // have none of stays beside its neighbour. An entry of another
            // database is read by its track id all the same: its place may
            // be that track's, nothing of it is lost.
            std::map<std::int64_t, std::string> fileOf;
            auto &index = sharedEngineTrackFiles(ctx, *engineSession);
            for (const std::string &file : files) {
                if (!file.empty()) {
                    for (const std::int64_t id : engineIdsOf(ctx, index, file)) {
                        fileOf.emplace(id, file);
                    }
                }
            }
            std::vector<std::string> held;
            for (const std::int64_t id : engineTracks) {
                const auto at = fileOf.find(id);
                held.push_back(at == fileOf.end() ? std::string() : at->second);
            }
            keys[QStringLiteral("engine")] = keysOf(held, "engine");
        }
    }
    const auto shown = keys.find(shownIn);
    if (shown == keys.end()) {
        ctx.log().record(std::string(label) + ": no list of \"" + playlist + "\" to follow in " + shownIn.toStdString()
                         + ", so the other libraries keep their order");
        return 0;
    }
    int written = 0;
    const auto inOrder = [&](const QString &library, const auto &ids) {
        std::decay_t<decltype(ids)> wanted;
        for (const std::size_t place : domain::orderFollowing(shown->second, keys.at(library))) {
            wanted.push_back(ids.at(place));
        }
        return wanted;
    };
    const auto wrote = [&](const char *library) {
        ++written;
        ctx.log().record(std::string(label) + ": \"" + playlist + "\" in " + library + " is in the order shown in "
                         + shownIn.toStdString() + " now");
    };
    if (shownIn != QLatin1String("rekordbox") && keys.count(QStringLiteral("rekordbox"))) {
        infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, *pdbSession);
        if (rows.reorderPlaylist(*pdbList, inOrder(QStringLiteral("rekordbox"), rows.playlistTrackIds(*pdbList)))) {
            rows.endEdit();
            pdbSession->noteItemApplied();
            wrote("rekordbox");
        }
    }
    if (shownIn != QLatin1String("onelibrary") && oneLibraryList) {
        std::vector<int64_t> ids;
        for (const auto &[content, sequence] : oneLibrary->playlistContentById(*oneLibraryList)) {
            ids.push_back(content);
        }
        if (oneLibrary->reorderPlaylistContent(playlist, inOrder(QStringLiteral("onelibrary"), ids))) {
            wrote("OneLibrary");
        }
    }
    if (shownIn != QLatin1String("engine") && engineList) {
        const std::vector<std::int64_t> wanted = inOrder(QStringLiteral("engine"), engineTracks);
        if (std::set<std::int64_t>(engineTracks.begin(), engineTracks.end()).size() != engineTracks.size()) {
            if (wanted != engineTracks) {
                note(QStringLiteral("\"%1\" keeps its own order in Engine DJ: it lists a track more than once there. "
                                    "Remove the second one in Engine DJ, then edit the playlist here again.")
                         .arg(QString::fromStdString(playlist)));
            }
        } else if (infrastructure::engine::reorderEnginePlaylistById(engineSession->writeRoot(), *engineList, wanted)) {
            engineSession->noteItemApplied();
            wrote("Engine DJ");
        }
    }
    return written;
}

// #564: where each add of this save left its file in the playlist, by the
// change's id: added, or in it already. What the other half of a move goes by.
struct AddsApplied
{
    std::map<QString, QStringList> in;
};
const std::string AddsAppliedKey = "playlist-edits:adds-applied";

// The removals of moves left alone because the add did not get there, for
// the save's summary: one sentence for all the tracks of one move.
struct NotMoved
{
    using Move = std::tuple<std::string, QString, QString>;  // from, to, the libraries as spoken
    std::map<Move, std::vector<std::pair<QString, QString>>> tracks;  // change id, title
};

void noteNotMoved(SaveContext &ctx, const QString &changeId, const QString &title, const std::string &from,
                  const QString &to, const QStringList &libraries)
{
    static const std::string key = "playlist-edits:not-moved";
    ctx.log().record("playlist-remove: \"" + title.toStdString() + "\" stays in \"" + from + "\" in "
                     + spokenLibraries(libraries).toStdString() + ": this save did not put it into \"" + to.toStdString()
                     + "\" there");
    bool created = false;
    auto &notMoved = ctx.sharedForWholeSave<NotMoved>(key, [&]() {
        created = true;
        return std::make_unique<NotMoved>();
    });
    notMoved.tracks[{from, to, spokenLibraries(libraries)}].emplace_back(changeId, title);
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *landed = ctx.sharedForWholeSaveIfPresent<NotMoved>(key);
        if (landed == nullptr) {
            return;
        }
        for (const auto &[move, tracks] : landed->tracks) {
            QStringList titles;
            for (const auto &[id, title] : tracks) {
                if (after.appliedIds.contains(id) && !addsNotTaken(ctx).said.contains(id)) {
                    titles << title;
                }
            }
            if (titles.isEmpty()) {
                continue;
            }
            const auto &[from, to, libraries] = move;
            const QString source = QString::fromStdString(from);
            QString text = titles.size() == 1
                ? QStringLiteral("\"%1\" was not taken out of \"%2\" in %3, because it was not added to \"%4\" there.")
                      .arg(titles.first(), source, libraries, to)
                : QStringLiteral("%1 tracks were not taken out of \"%2\" in %3, because they were not added to \"%4\" there.")
                      .arg(QString::number(titles.size()), source, libraries, to);
            // Deleted by this save, it has nothing left to move.
            if (!after.appliedIds.contains(DeletePlaylistChange::idFor(from))) {
                text += titles.size() == 1 ? QStringLiteral(" To move it, add it to \"%1\" there first.").arg(to)
                                           : QStringLiteral(" To move them, add them to \"%1\" there first.").arg(to);
            }
            ctx.addSummaryNote(text);
        }
    });
}
}  // namespace

std::optional<AddToPlaylistChange::NotTaken> AddToPlaylistChange::notTakenBy(SaveContext &ctx, const std::string &filePath,
                                                                             const std::string &except)
{
    AddsNotTaken &all = addsNotTaken(ctx);
    const std::string key = application::normalizedPathKey(filePath);
    const auto of = all.adds.find(key);
    if (of == all.adds.end()) {
        return std::nullopt;
    }
    std::optional<NotTaken> meantFor;
    for (const auto &[playlist, add] : of->second) {
        if (playlist != except && !all.deletedPlaylists.contains(playlist) && !meantFor) {
            meantFor = NotTaken{playlist, add.gone};
        }
    }
    // The delete says it of the track, or takes it along: "add it to that
    // playlist again" is no advice then. Another reason than a playlist
    // that is gone is said by the add alone.
    for (const auto &[playlist, add] : of->second) {
        if (!meantFor || (add.gone && (playlist == meantFor->playlist || all.deletedPlaylists.contains(playlist)))) {
            all.said.insert(add.id);
        }
    }
    if (const auto removals = all.removals.find(key); removals != all.removals.end()) {
        all.said.insert(removals->second.begin(), removals->second.end());
    }
    return meantFor;
}

ChangeOutcome AddToPlaylistChange::apply(SaveContext &ctx)
{
    m_foundInPlaylist = false;
    m_reordered = false;
    // Its import was left out, which said why: no row to look for.
    m_importLeftOut = m_forImport && ImportTrackChange::leftOut(ctx, m_filePath);
    if (m_importLeftOut) {
        return ChangeOutcome::leaveAlone();
    }
    std::map<std::string, AddsNotTaken::Add> &notTaken = addsNotTaken(ctx).adds[application::normalizedPathKey(m_filePath)];
    notTaken[m_playlist] = {id(), false};
    QStringList libraries;
    RowsNotTold notTold;
    try {
        // An import's add finds the playlist by its titles in each library.
        libraries = m_titles.empty() ? onlyWhereItIs(ctx, id(), m_libraries, m_pioneerRoot, m_enginePath, m_playlist,
                                                     m_only, AddLabel)
                                     : m_libraries;
        notTold = rowsNotTold(ctx, libraries, m_pioneerRoot, m_enginePath, {m_filePath}, AddLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!notTold.only.empty()) {
        return leftAloneNotTold(ctx, id(),
                                QStringLiteral("\"%1\" was not added to \"%2\"").arg(m_title, QString::fromStdString(m_playlist)),
                                notTold.only, QStringLiteral("add the track again"));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    int added = 0;
    int aligned = 0;  // in another order before: the whole of it written
    std::vector<std::string> leftAlone;
    // #410: the libraries whose playlist held the file already (the
    // writer added nothing), and those with no row for it, which the
    // stager asked about before it staged the add.
    QStringList alreadyIn;
    QStringList addedIn;
    QStringList withoutRow;
    // The libraries where the node at that path is a folder: said in the
    // save's summary too.
    QStringList folders;
    // Added, but not put at the place asked (it should never be: the add
    // just made the file's one entry).
    std::vector<std::string> notPlaced;
    // #361: where Engine's playlist is a folder on the Pioneer side (it
    // holds playlists as well as tracks in Engine), the track goes to the
    // folder's "<name> tracks" playlist, paired on the stick. Engine's id
    // of the playlist, resolved once for that and for Engine's own add.
    std::optional<std::optional<std::int64_t>> engineList;
    const auto engineListId = [&]() -> std::optional<std::int64_t> {
        if (!engineList) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, AddLabel);
            std::optional<std::int64_t> listId;
            const std::vector<std::string> &engineTitles = titlesIn(QStringLiteral("engine"));
            if (engineTitles.empty()) {
                listId = engineListIdOf(session, m_playlist);
            } else {
                const auto lists = djsEnginePlaylistsByTitles(session, engineTitles);
                if (lists.size() > 1) {
                    throw std::runtime_error("Engine has more than one playlist titled \"" + joinedTitles(engineTitles)
                                             + "\" in one folder");
                }
                if (!lists.empty()) {
                    listId = lists.front();
                }
            }
            engineList = listId;
        }
        return *engineList;
    };
    const bool engineToo = libraries.contains(QStringLiteral("engine"));
    const std::string stickRoot = stickRootOfPioneer(m_pioneerRoot);
    // #528: the libraries where the playlist the import is to make waits for
    // a first track, less those that get this one: made there now.
    QStringList notMadeYet;
    const auto oneLibraryHasRow = [&](infrastructure::onelibrary::OneLibraryCueWriter &writer) {
        try {
            return !writer.contentIdsForFile(m_filePath).empty();
        } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
            return false;
        }
    };
    const auto hasRowIn = [&](const QString &library) {
        if (library == QLatin1String("rekordbox")) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, AddLabel);
            return !sharedPdbRows(ctx, session).trackIdsForFile(pioneer, m_filePath, &askWhoseRow(ctx)).empty();
        }
        if (library == QLatin1String("onelibrary")) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), AddLabel);
            return oneLibraryHasRow(sharedOneLibraryWriter(ctx, pioneer));
        }
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, AddLabel);
        infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
        const auto ids = sharedEngineTrackFiles(ctx, session).idsForFile(m_filePath, spellings, &askWhoseRow(ctx));
        return ids.size() == 1 || spellings.spelledAlike.size() == 1;
    };
    const auto makeWaitingPlaylist = [&] {
        PlaylistsToMake::One *one = playlistToMake(ctx, m_playlist);
        if (one == nullptr) {
            return;
        }
        QStringList now;
        for (const QString &library : libraries) {
            if (one->missing.contains(library)) {
                (hasRowIn(library) ? now : notMadeYet) << library;
            }
        }
        if (!now.isEmpty()) {
            makeNow(ctx, m_playlist, *one, now);
        }
    };
    std::optional<TracksChildren> children;
    bool childrenChanged = false;
    QStringList childNotes;
    // The "<name> tracks" playlist of the folder `folderId` in `format`,
    // made now when there is none yet; nothing (a note saying why, or no
    // Engine playlist to pair it with) where the track stays out.
    const auto tracksChild = [&](const std::string &format, const QString &library, std::int64_t folderId,
                                 const std::vector<TreeNode> &tree,
                                 const std::function<std::vector<std::string>(std::int64_t)> &filesOf,
                                 const std::function<std::int64_t(const std::string &)> &create)
        -> std::optional<std::int64_t> {
        const auto engineId = engineToo ? engineListId() : std::nullopt;
        if (!engineId) {
            return std::nullopt;
        }
        // Not in the undo copy (rekordbox has a plain playlist there, so
        // filesToBackup() left the pairing file out): nothing is paired.
        // The pioneer library's own spelling (#512).
        const std::string spelled = playlistIn(QString::fromStdString(format));
        if (!addMayPair(ctx, m_libraries, m_pioneerRoot, playlistIn(QStringLiteral("rekordbox")),
                        titlesIn(QStringLiteral("rekordbox")))) {
            // No pair is made, so nothing for Sync to ask about later:
            // the note says what to do instead.
            const QString name = QString::fromStdString(spelled);
            childNotes << (format == "onelibrary"
                               ? QStringLiteral("\"%1\" was added in Engine and rekordbox, not in OneLibrary: there "
                                                "\"%2\" is a folder, while in rekordbox it was a playlist when the save "
                                                "began. Add the track to a playlist inside that folder in OneLibrary, "
                                                "or rename one of the two.")
                                     .arg(m_title, name)
                               : QStringLiteral("\"%1\" was not added to \"%2\" in %3: it became a folder there in "
                                                "this same save. Add the track again to have it go into that folder.")
                                     .arg(m_title, name, library));
            return std::nullopt;
        }
        if (!children) {
            children = tracksChildrenOf(ctx, stickRoot);
        }
        QString why;
        const auto onlyEngineFiles = [&](const std::vector<std::string> &files) {
            return onlyEngineTracks(ctx, m_enginePath, *engineId, files, AddLabel);
        };
        const QString outcome = QStringLiteral("\"%1\" was added to \"%2\" in %3, not in %4")
                                    .arg(m_title, QString::fromStdString(spelled),
                                         productName(domain::product_names::kEngineDj), library);
        const auto child = tracksChildIn(*children, childrenChanged, format, library, folderId, *engineId, spelled,
                                         tree, filesOf, onlyEngineFiles, create, why, outcome, [&] {
                                             return unsureRenamedChildOf(ctx, m_enginePath.toStdString(), children->pairs,
                                                                         format, pioneerTreeOf(tree), folderId, filesOf,
                                                                         outcome);
                                         });
        if (!child) {
            childNotes << why;
        }
        return child;
    };
    try {
        makeWaitingPlaylist();
        if (libraries.contains(QStringLiteral("rekordbox"))) {
            // This library's spelling (#512).
            const std::vector<std::string> &titles = titlesIn(QStringLiteral("rekordbox"));
            const std::string playlistPath = playlistIn(QStringLiteral("rekordbox"));
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, AddLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            std::optional<std::uint32_t> playlist;
            bool isFolder = false;
            if (titles.empty()) {
                playlist = pdbPlaylistId(rows, playlistPath);
                isFolder = playlist && folderAt(rows.playlistTree(), playlistPath);
            } else {
                const auto nodes = playlistNodesByTitles(rows.playlistTree(), titles);
                if (nodes.size() > 1) {
                    throw std::runtime_error("rekordbox has more than one playlist titled \"" + playlistPath
                                             + "\" in one folder");
                }
                if (!nodes.empty()) {
                    playlist = nodes.front().id;
                    isFolder = nodes.front().isFolder;
                }
            }
            // Every row the reader lists for the file, in any spelling, is
            // the file: the entry goes to the first, which is a row in the
            // file's exact spelling where there is one (trackIdsForFile()),
            // the row OneLibrary's lookup takes too.
            const auto ids = rows.trackIdsForFile(pioneer, m_filePath, &askWhoseRow(ctx));
            const auto notesBefore = childNotes.size();
            if (playlist && isFolder && !ids.empty()) {
                const std::uint32_t folderId = *playlist;
                const auto child = tracksChild(
                    "rekordbox", QStringLiteral("rekordbox"), folderId, treeNodesOf(rows.playlistTree()),
                    [&](std::int64_t childId) {
                        return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(childId));
                    },
                    [&](const std::string &name) -> std::int64_t {
                        const auto made = rows.createPlaylist(folderId, name, false, 0, /*titleMayHoldSlash=*/true);
                        rows.endEdit();
                        return made;
                    });
                if (child) {
                    playlist = static_cast<std::uint32_t>(*child);
                    isFolder = false;
                }
            }
            if (playlist && isFolder && !ids.empty()) {
                leftAlone.push_back("rekordbox's \"" + playlistPath + "\" is a folder, not a playlist");
                if (childNotes.size() == notesBefore) {
                    folders << QStringLiteral("rekordbox");
                }
            } else if (!playlist || ids.empty()) {
                const bool noRow = playlist || notMadeYet.contains(QStringLiteral("rekordbox"));
                leftAlone.push_back(noRow ? "rekordbox has no row for the file" : "rekordbox has no such playlist");
                if (noRow) {
                    withoutRow << QStringLiteral("rekordbox");
                }
            } else if (rows.appendPlaylistEntries(*playlist, {ids.front()}) == 0) {
                alreadyIn << QStringLiteral("rekordbox");
            } else {
                rows.endEdit();
                session.noteItemApplied();
                ++added;
                addedIn << QStringLiteral("rekordbox");
                // At its place: the entries rewritten in the new order, as
                // a move within the playlist writes them (MoveInPlaylistChange).
                if (m_toIndex) {
                    std::string why;
                    if (const auto order = movedOrder(ctx, "rekordbox", *playlist, rows.playlistTrackIds(*playlist),
                                                      std::set<uint32_t>{ids.front()}, *m_toIndex, "rekordbox", why)) {
                        if (rows.reorderPlaylist(*playlist, *order)) {
                            rows.endEdit();
                        }
                    } else {
                        notPlaced.push_back(why);
                    }
                }
            }
        }
        if (libraries.contains(QStringLiteral("onelibrary"))) {
            // This library's spelling (#512).
            const std::vector<std::string> &titles = titlesIn(QStringLiteral("onelibrary"));
            const std::string playlistPath = playlistIn(QStringLiteral("onelibrary"));
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), AddLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            std::optional<std::int64_t> byTitles;
            bool none = false;
            bool isFolder = false;
            if (titles.empty()) {
                requireOneOneLibraryPlaylist(writer, playlistPath);
                none = writer.playlistCountAtPath(playlistPath) == 0;
                isFolder = !none && folderAt(writer.playlistTree(), playlistPath);
            } else {
                const auto nodes = playlistNodesByTitles(writer.playlistTree(), titles);
                if (nodes.size() > 1) {
                    throw std::runtime_error("OneLibrary has more than one playlist titled \"" + playlistPath
                                             + "\" in one folder");
                }
                none = nodes.empty();
                if (!none) {
                    byTitles = nodes.front().id;
                    isFolder = nodes.front().isFolder;
                }
            }
            // #361: the folder's "<name> tracks" playlist, by its id; by
            // path too (for the placing) where that path names it alone.
            std::optional<std::string> childPath;
            const auto notesBefore = childNotes.size();
            // A folder is no obstacle where the track has a row (#361).
            const bool folderButNoRow = !none && isFolder && !oneLibraryHasRow(writer);
            if (!none && isFolder && !folderButNoRow) {
                const auto tree = writer.playlistTree();
                std::optional<std::int64_t> folderId = byTitles;
                if (!folderId) {
                    std::vector<std::int64_t> atPath;
                    for (const auto &[node, spelled] : spelledPaths(tree)) {
                        if (spelled == playlistPath) {
                            atPath.push_back(node.id);
                        }
                    }
                    if (atPath.size() == 1) {
                        folderId = atPath.front();
                    }
                }
                if (folderId) {
                    std::string childName;
                    const auto child = tracksChild(
                        "onelibrary", QStringLiteral("OneLibrary"), *folderId, treeNodesOf(tree),
                        [&](std::int64_t childId) { return oneLibraryPlaylistFiles(writer, stickRoot, childId); },
                        [&](const std::string &name) -> std::int64_t {
                            return writer.createPlaylistUnder(*folderId, name, false, 0);
                        });
                    if (child) {
                        for (const auto &node : writer.playlistTree()) {
                            if (node.id == *child) {
                                childName = node.name;
                            }
                        }
                        byTitles = *child;
                        isFolder = false;
                        if (titles.empty() && !childName.empty()
                            && writer.playlistCountAtPath(playlistPath + "/" + childName) == 1) {
                            childPath = playlistPath + "/" + childName;
                        }
                    }
                }
            }
            if (folderButNoRow || (none && notMadeYet.contains(QStringLiteral("onelibrary")))) {
                leftAlone.push_back("OneLibrary has no row for the file");
                withoutRow << QStringLiteral("onelibrary");
            } else if (none) {
                leftAlone.push_back("OneLibrary has no such playlist");
            } else if (isFolder) {
                leftAlone.push_back("OneLibrary's \"" + playlistPath + "\" is a folder, not a playlist");
                if (childNotes.size() == notesBefore) {
                    folders << QStringLiteral("onelibrary");
                }
            } else {
                bool addedHere = false;
                try {
                    addedHere = byTitles ? writer.addToPlaylistById(*byTitles, m_filePath)
                                         : writer.addToPlaylist(playlistPath, m_filePath);
                    if (!addedHere) {
                        alreadyIn << QStringLiteral("onelibrary");
                    }
                } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    leftAlone.push_back("OneLibrary has no row for the file");
                    withoutRow << QStringLiteral("onelibrary");
                }
                if (addedHere) {
                    ++added;
                    addedIn << QStringLiteral("onelibrary");
                    const std::string placedPath = childPath ? *childPath : playlistPath;
                    if (m_toIndex && byTitles && !childPath) {
                        notPlaced.push_back("OneLibrary's playlist is found by its titles, and placing goes by path");
                    } else if (const auto listId = m_toIndex ? oneLibraryListAt(writer, placedPath) : std::nullopt) {
                        const auto file = writer.contentIdsForFile(m_filePath);
                        std::vector<int64_t> order;
                        for (const auto &[content, sequence] : writer.playlistContent(placedPath)) {
                            order.push_back(content);
                        }
                        std::string why;
                        if (const auto wanted = movedOrder(ctx, "onelibrary", *listId, order,
                                                           std::set<int64_t>(file.begin(), file.end()), *m_toIndex,
                                                           "OneLibrary", why)) {
                            writer.reorderPlaylistContent(placedPath, *wanted);
                        } else {
                            notPlaced.push_back(why);
                        }
                    } else if (m_toIndex) {
                        notPlaced.push_back("OneLibrary's playlist was not found again");
                    }
                }
            }
        }
        if (libraries.contains(QStringLiteral("engine"))) {
            const std::string engine = m_enginePath.toStdString();
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, AddLabel);
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            auto ids = sharedEngineTrackFiles(ctx, session).idsForFile(m_filePath, spellings, &askWhoseRow(ctx));
            // #435: several rows of the file's key, one of them spelled as
            // the file: that one, as rekordbox and OneLibrary take it. A
            // row whose file is gone is not told from the file's own.
            std::vector<std::int64_t> sameFileElsewhere;
            if (ids.size() > 1 && spellings.spelledAlike.size() == 1) {
                ids = spellings.spelledAlike;
                sameFileElsewhere = spellings.sameFileElsewhere;
            }
            const std::optional<std::int64_t> listId = engineListId();
            // The playlist holds the file already by another of its rows,
            // one the stick says is that very file: in it already, never a
            // second entry beside it. A row whose file is gone is no such row.
            const auto heldByAnotherRow = [&]() {
                if (sameFileElsewhere.empty()) {
                    return false;
                }
                const auto held = infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), *listId);
                return std::any_of(held.begin(), held.end(), [&](std::int64_t member) {
                    return std::find(sameFileElsewhere.begin(), sameFileElsewhere.end(), member) != sameFileElsewhere.end();
                });
            };
            if (!listId && !notMadeYet.contains(QStringLiteral("engine"))) {
                leftAlone.push_back("Engine has no such playlist");
            } else if (ids.size() != 1) {
                // None: Engine does not have the track. Two: which one the
                // playlist should hold is a guess.
                leftAlone.push_back(ids.empty() ? "Engine has no row for the file"
                                                : "Engine has " + std::to_string(ids.size()) + " rows for the file");
                if (ids.empty()) {
                    withoutRow << QStringLiteral("engine");
                } else {
                    // Never in the log alone: the save's summary says it.
                    noteLeftAlone(ctx, id(),
                                  QStringLiteral("\"%1\" was not added to \"%2\" in %3: it has %4 rows for that file, "
                                                 "so which one the playlist should hold is not known. Remove the extra "
                                                 "one in %3, or look in Library Health if its file is missing, then add "
                                                 "the track again.")
                                      .arg(m_title, QString::fromStdString(playlistIn(QStringLiteral("engine"))),
                                           productName(domain::product_names::kEngineDj))
                                      .arg(ids.size()));
                    // That says all there is to say of Engine: nothing was
                    // changed there.
                    notTold.beside.erase("engine");
                }
            } else if (heldByAnotherRow()
                       || !infrastructure::engine::insertIntoEnginePlaylistById(session.writeRoot(), *listId, ids.front(),
                                                                                std::nullopt)) {
                alreadyIn << QStringLiteral("engine");
            } else {
                session.noteItemApplied();
                ++added;
                addedIn << QStringLiteral("engine");
                if (m_toIndex) {
                    // Relinked after the entry before its place, or first.
                    const auto order = infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), *listId);
                    std::string why;
                    if (const auto wanted =
                            movedOrder(ctx, "engine", *listId, order, std::set<std::int64_t>{ids.front()}, *m_toIndex,
                                       std::string(domain::product_names::kEngineDj), why)) {
                        const auto at = std::find(wanted->begin(), wanted->end(), ids.front());
                        const std::optional<std::int64_t> after =
                            at == wanted->begin() ? std::nullopt : std::optional<std::int64_t>(*(at - 1));
                        infrastructure::engine::moveInEnginePlaylistById(session.writeRoot(), *listId, ids.front(), after);
                    } else {
                        notPlaced.push_back(why);
                    }
                }
            }
        }
        if (childrenChanged) {
            stageTracksChildren(ctx, stickRoot, children->pairs);
        }
        aligned = followShownOrder(ctx, id(), m_shownIn, libraries, m_pioneerRoot, m_enginePath, m_playlist, AddLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!alreadyIn.isEmpty() || !addedIn.isEmpty()) {
        notTaken.erase(m_playlist);
    }
    if (!m_forImport) {
        ctx.sharedForWholeSave<AddsApplied>(AddsAppliedKey, [] { return std::make_unique<AddsApplied>(); }).in[id()] =
            alreadyIn + addedIn;
    }
    // Deleted since the add was staged (another page, or a player): said
    // in the save's summary, not only in the log (#461).
    QStringList gone;
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-add: \"" + m_filePath + "\" not added to \"" + m_playlist + "\" there: " + why);
        for (const auto &[says, library] : {std::pair{"rekordbox has no such playlist", "rekordbox"},
                                            std::pair{"OneLibrary has no such playlist", "onelibrary"},
                                            std::pair{"Engine has no such playlist", "engine"}}) {
            if (why == says) {
                gone << QString::fromLatin1(library);
            }
        }
    }
    if (!gone.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not added to \"%2\" in %3: that playlist is no longer on the stick. "
                                     "Make it again, then add the track to it.")
                          .arg(m_title, QString::fromStdString(m_playlist), spokenLibraries(gone)));
    }
    folders = leftAloneIn(folders, m_leftOutFolders);
    if (!folders.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not added to \"%2\" in %3: there it is a folder, not a playlist.")
                          .arg(m_title, QString::fromStdString(m_playlist), spokenLibraries(folders)));
    }
    if (const auto add = notTaken.find(m_playlist); add != notTaken.end()) {
        add->second.gone = !gone.isEmpty() && gone.size() == libraries.size()
            && folders.isEmpty() && childNotes.isEmpty() && notTold.beside.empty();
    }
    for (const auto &why : childNotes) {
        ctx.log().record("playlist-add: \"" + m_filePath + "\" not added to \"" + m_playlist + "\" there: "
                         + why.toStdString());
        noteLeftAlone(ctx, id(), why);
    }
    for (const auto &why : notPlaced) {
        ctx.log().record("playlist-add: \"" + m_filePath + "\" added to \"" + m_playlist + "\" but not placed there: "
                         + why);
    }
    // #410: in the playlist already wherever it could go (the libraries
    // without a row for the file were known when the add was staged):
    // found done, not added. Where followShownOrder() wrote the order on
    // the way, the save's summary says that instead (onlyReordered()).
    if (added == 0 && !alreadyIn.isEmpty() && alreadyIn.size() + withoutRow.size() == libraries.size()
        && folders.isEmpty() && childNotes.isEmpty()) {
        m_foundInPlaylist = true;
        m_reordered = aligned > 0;
        ctx.log().record("playlist-add: \"" + m_filePath + "\" is in \"" + m_playlist + "\" already in "
                         + spokenLibraries(alreadyIn).toStdString() + ", nothing added"
                         + (m_reordered ? "; the order of " + m_shownIn.toStdString() + " written to the others"
                                        : std::string()));
        return ChangeOutcome::skip();
    }
    if (added == 0 && aligned == 0) {
        ctx.log().record("playlist-add: \"" + m_filePath + "\" added to \"" + m_playlist + "\" nowhere, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-add: added \"" + m_filePath + "\" to \"" + m_playlist + "\""
                     + (m_toIndex ? " at position " + std::to_string(*m_toIndex + 1) : std::string()) + " in "
                     + std::to_string(added) + " libraries");
    noteRowsNotTold(ctx, m_title, notTold.beside);
    return ChangeOutcome::success();
}

RemoveFromPlaylistChange::RemoveFromPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist,
                                                   std::string filePath, QString title, QStringList libraries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_filePath(std::move(filePath)), m_title(std::move(title)), m_libraries(std::move(libraries))
{
}

QString RemoveFromPlaylistChange::idFor(const std::string &playlist, const std::string &filePath)
{
    return QStringLiteral("addcue:remove-from-playlist:") + QString::fromStdString(playlist) + PlaylistFileSeparator
           + QString::fromStdString(filePath);
}

QString RemoveFromPlaylistChange::id() const
{
    return idFor(m_playlist, m_filePath);
}

QStringList RemoveFromPlaylistChange::unitKeys() const
{
    return m_addId.isEmpty() ? QStringList{id()} : QStringList{id(), m_addId};
}

QString RemoveFromPlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString RemoveFromPlaylistChange::description() const
{
    return QStringLiteral("Remove \"%1\" from \"%2\"").arg(m_title, QString::fromStdString(m_playlist));
}

QString RemoveFromPlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString RemoveFromPlaylistChange::subject() const
{
    return m_title;
}

QString RemoveFromPlaylistChange::unit() const
{
    return QStringLiteral("playlist entries");
}

QString RemoveFromPlaylistChange::verb() const
{
    return QStringLiteral("removed");
}

QStringList RemoveFromPlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> RemoveFromPlaylistChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, RemoveLabel, /*writesMarks=*/false);
}

ChangeOutcome RemoveFromPlaylistChange::apply(SaveContext &ctx)
{
    QStringList wanted = m_libraries;
    if (!m_addId.isEmpty()) {
        // Nothing is known of an add that was left alone, or had no turn
        // before this one: taken out nowhere then.
        QStringList in;
        if (const auto *adds = ctx.sharedForWholeSaveIfPresent<AddsApplied>(AddsAppliedKey)) {
            if (const auto add = adds->in.find(m_addId); add != adds->in.end()) {
                in = add->second;
            }
        }
        QStringList stays;
        wanted.clear();
        for (const QString &library : m_libraries) {
            (in.contains(library) ? wanted : stays) << library;
        }
        if (!stays.isEmpty()) {
            addsNotTaken(ctx).removals[application::normalizedPathKey(m_filePath)].insert(id());
            noteNotMoved(ctx, id(), m_title, m_playlist, m_moveTo, stays);
        }
        if (wanted.isEmpty()) {
            return ChangeOutcome::leaveAlone();
        }
    }
    QStringList libraries;
    RowsNotTold notTold;
    try {
        libraries = onlyWhereItIs(ctx, id(), wanted, m_pioneerRoot, m_enginePath, m_playlist, m_only, RemoveLabel);
        notTold = rowsNotTold(ctx, libraries, m_pioneerRoot, m_enginePath, {m_filePath}, RemoveLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!notTold.only.empty()) {
        return leftAloneNotTold(ctx, id(),
                                QStringLiteral("\"%1\" was not taken out of \"%2\"").arg(m_title, QString::fromStdString(m_playlist)),
                                notTold.only, QStringLiteral("take the track out again"));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    size_t removed = 0;
    int aligned = 0;  // in another order before: the whole of it written
    // #361: where Engine's playlist is a folder on the Pioneer side, its
    // own tracks are in the folder's paired "<name> tracks" playlist: the
    // track comes out of that one too, in the same save. Only a pairing
    // Seabass can show is still its own (pairedChildIn()); any other is
    // left for Sync to ask about.
    const bool engineToo = libraries.contains(QStringLiteral("engine"));
    const std::string stickRoot = stickRootOfPioneer(m_pioneerRoot);
    const auto pairedChild = [&](const std::string &format, std::int64_t folderId, const std::vector<TreeNode> &tree,
                                 const std::function<std::vector<std::string>(std::int64_t)> &filesOf)
        -> std::optional<std::int64_t> {
        if (!engineToo) {
            return std::nullopt;
        }
        FormatWriteSession &engine =
            sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, RemoveLabel);
        const auto engineId = engineListIdOf(engine, m_playlist);
        if (!engineId) {
            return std::nullopt;
        }
        const TracksChildren children = tracksChildrenOf(ctx, stickRoot);
        std::int64_t childId = 0;
        const auto onlyEngine = [&](std::int64_t id) {
            return onlyEngineTracks(ctx, m_enginePath, *engineId, filesOf(id), RemoveLabel);
        };
        if (pairedChildIn(children.pairs, format, folderId, *engineId, tree, onlyEngine, childId)
            != PairedChild::Valid) {
            return std::nullopt;
        }
        return childId;
    };
    try {
        if (libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, RemoveLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            auto playlist = pdbPlaylistId(rows, m_playlist);
            const auto ids = rows.trackIdsForFile(pioneer, m_filePath, &askWhoseRow(ctx));
            if (playlist && !ids.empty() && folderAt(rows.playlistTree(), m_playlist)) {
                const std::uint32_t folderId = *playlist;
                const auto child =
                    pairedChild("rekordbox", folderId, treeNodesOf(rows.playlistTree()), [&](std::int64_t childId) {
                        return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(childId));
                    });
                playlist = child ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(*child)) : std::nullopt;
            }
            if (playlist && !ids.empty()) {
                countTakenOut(ctx, "rekordbox", *playlist, std::set<std::int64_t>(ids.begin(), ids.end()),
                              [&] { return wideIds(rows.playlistTrackIds(*playlist)); });
                const size_t n = rows.removePlaylistEntries(*playlist, std::set<uint32_t>(ids.begin(), ids.end()));
                if (n > 0) {
                    rows.endEdit();
                    session.noteItemApplied();
                    removed += n;
                }
            }
        }
        if (libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), RemoveLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            requireOneOneLibraryPlaylist(writer, m_playlist);
            std::string path = m_playlist;
            if (writer.playlistCountAtPath(m_playlist) == 1 && folderAt(writer.playlistTree(), m_playlist)) {
                const auto tree = writer.playlistTree();
                std::int64_t folderId = 0;
                for (const auto &[node, spelled] : spelledPaths(tree)) {
                    folderId = spelled == m_playlist ? node.id : folderId;
                }
                const auto child = pairedChild("onelibrary", folderId, treeNodesOf(tree), [&](std::int64_t childId) {
                    return oneLibraryPlaylistFiles(writer, stickRoot, childId);
                });
                std::string childName;
                for (const auto &node : tree) {
                    childName = child && node.id == *child ? node.name : childName;
                }
                if (!childName.empty()) {
                    path = m_playlist + "/" + childName;
                    if (writer.playlistCountAtPath(path) != 1) {
                        throw std::runtime_error("OneLibrary has more than one \"" + path
                                                 + "\", so Seabass cannot tell which one holds the tracks of \""
                                                 + m_playlist + "\". Rename one of them in rekordbox, then save again.");
                    }
                }
            }
            try {
                if (const auto listId = oneLibraryListAt(writer, path)) {
                    const auto ids = writer.contentIdsForFile(m_filePath);
                    countTakenOut(ctx, "onelibrary", *listId, std::set<std::int64_t>(ids.begin(), ids.end()), [&] {
                        std::vector<std::int64_t> order;
                        for (const auto &[content, sequence] : writer.playlistContentById(*listId)) {
                            order.push_back(content);
                        }
                        return order;
                    });
                }
                removed += writer.removeFromPlaylist(path, m_filePath) ? 1 : 0;
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                // OneLibrary does not list the file: nothing to take out.
            }
        }
        if (libraries.contains(QStringLiteral("engine"))) {
            const std::string engine = m_enginePath.toStdString();
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, RemoveLabel);
            const auto listId = engineListIdOf(session, m_playlist);
            // Relative to the stick's library folder, not the write root:
            // a save may write Engine through a scratch copy elsewhere.
            for (const std::int64_t id : engineIdsOf(ctx, sharedEngineTrackFiles(ctx, session), m_filePath)) {
                if (!listId) {
                    throw std::runtime_error("Engine has no playlist \"" + m_playlist + "\" to take the track out of");
                }
                countTakenOut(ctx, "engine", *listId, {id}, [&] {
                    return infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), *listId);
                });
                if (infrastructure::engine::removeFromEnginePlaylistById(session.writeRoot(), *listId, id)) {
                    session.noteItemApplied();
                    ++removed;
                }
            }
        }
        aligned = followShownOrder(ctx, id(), m_shownIn, libraries, m_pioneerRoot, m_enginePath, m_playlist, RemoveLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (removed == 0 && aligned == 0) {
        ctx.log().record("playlist-remove: \"" + m_filePath + "\" is not in \"" + m_playlist + "\" any more, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-remove: took \"" + m_filePath + "\" out of \"" + m_playlist + "\"");
    noteRowsNotTold(ctx, m_title, notTold.beside);
    return ChangeOutcome::success();
}

MoveInPlaylistChange::MoveInPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist,
                                           std::string filePath, QString title, int toIndex, QStringList libraries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_filePath(std::move(filePath)), m_title(std::move(title)), m_toIndex(toIndex), m_libraries(std::move(libraries))
{
}

QString MoveInPlaylistChange::idFor(const std::string &playlist, const std::string &filePath)
{
    return QStringLiteral("addcue:move-in-playlist:") + QString::fromStdString(playlist) + PlaylistFileSeparator
           + QString::fromStdString(filePath);
}

QString MoveInPlaylistChange::id() const
{
    return idFor(m_playlist, m_filePath);
}

QString MoveInPlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString MoveInPlaylistChange::description() const
{
    return QStringLiteral("Move \"%1\" to position %2 in \"%3\"")
        .arg(m_title)
        .arg(m_toIndex + 1)
        .arg(QString::fromStdString(m_playlist));
}

QString MoveInPlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString MoveInPlaylistChange::subject() const
{
    return m_title;
}

QString MoveInPlaylistChange::unit() const
{
    return QStringLiteral("playlist entries");
}

QString MoveInPlaylistChange::verb() const
{
    return QStringLiteral("moved");
}

QStringList MoveInPlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> MoveInPlaylistChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, MoveLabel, /*writesMarks=*/false);
}

ChangeOutcome MoveInPlaylistChange::apply(SaveContext &ctx)
{
    QStringList libraries;
    RowsNotTold notTold;
    try {
        libraries = onlyWhereItIs(ctx, id(), m_libraries, m_pioneerRoot, m_enginePath, m_playlist, m_only, MoveLabel);
        notTold = rowsNotTold(ctx, libraries, m_pioneerRoot, m_enginePath, {m_filePath}, MoveLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!notTold.only.empty()) {
        return leftAloneNotTold(ctx, id(),
                                QStringLiteral("\"%1\" was not moved in \"%2\"").arg(m_title, QString::fromStdString(m_playlist)),
                                notTold.only, QStringLiteral("move the track again"));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    int moved = 0;
    int aligned = 0;  // in another order before: the whole of it written
    std::vector<std::string> leftAlone;
    // Done as the list shows it, with nothing to write: past a track that
    // this save takes out, or that track itself.
    bool pastOneOut = false;
    try {
        if (libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, MoveLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            const auto playlist = pdbPlaylistId(rows, m_playlist);
            const auto ids = rows.trackIdsForFile(pioneer, m_filePath, &askWhoseRow(ctx));
            std::string why;
            if (!playlist) {
                leftAlone.push_back("rekordbox has no such playlist");
            } else if (const auto order = movedOrder(ctx, "rekordbox", *playlist, rows.playlistTrackIds(*playlist),
                                                     std::set<uint32_t>(ids.begin(), ids.end()), m_toIndex, "rekordbox", why,
                                                     &pastOneOut)) {
                if (rows.reorderPlaylist(*playlist, *order)) {
                    rows.endEdit();
                    session.noteItemApplied();
                    ++moved;
                } else {
                    leftAlone.push_back("rekordbox has it there already");
                }
            } else {
                leftAlone.push_back(why);
            }
        }
        if (libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), MoveLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            requireOneOneLibraryPlaylist(writer, m_playlist);
            const auto listId = oneLibraryListAt(writer, m_playlist);
            if (!listId) {
                leftAlone.push_back("OneLibrary has no such playlist");
            } else {
                std::vector<int64_t> file;
                try {
                    file = writer.contentIdsForFile(m_filePath);
                } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    // No row for the file: the playlist cannot hold it,
                    // which movedOrder says.
                }
                std::vector<int64_t> order;
                for (const auto &[content, sequence] : writer.playlistContent(m_playlist)) {
                    order.push_back(content);
                }
                std::string why;
                if (const auto wanted =
                        movedOrder(ctx, "onelibrary", *listId, order, std::set<int64_t>(file.begin(), file.end()),
                                   m_toIndex, "OneLibrary", why, &pastOneOut)) {
                    if (writer.reorderPlaylistContent(m_playlist, *wanted)) {
                        ++moved;
                    } else {
                        leftAlone.push_back("OneLibrary has it there already");
                    }
                } else {
                    leftAlone.push_back(why);
                }
            }
        }
        if (libraries.contains(QStringLiteral("engine"))) {
            const std::string engine = m_enginePath.toStdString();
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, MoveLabel);
            const auto listId = engineListIdOf(session, m_playlist);
            if (!listId) {
                leftAlone.push_back("Engine has no such playlist");
            } else {
                const auto ids = engineIdsOf(ctx, sharedEngineTrackFiles(ctx, session), m_filePath);
                const auto order = infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), *listId);
                std::string why;
                if (const auto wanted =
                        movedOrder(ctx, "engine", *listId, order, std::set<std::int64_t>(ids.begin(), ids.end()),
                                   m_toIndex, std::string(domain::product_names::kEngineDj), why, &pastOneOut)) {
                    // Engine orders by links, not numbers: the entry goes
                    // after the one before its new place, or first.
                    const auto at = std::find_if(wanted->begin(), wanted->end(), [&](std::int64_t id) {
                        return std::find(ids.begin(), ids.end(), id) != ids.end();
                    });
                    const std::optional<std::int64_t> after =
                        at == wanted->begin() ? std::nullopt : std::optional<std::int64_t>(*(at - 1));
                    if (infrastructure::engine::moveInEnginePlaylistById(session.writeRoot(), *listId, *at, after)) {
                        session.noteItemApplied();
                        ++moved;
                    } else {
                        leftAlone.push_back(productName(domain::product_names::kEngineDj).toStdString() + " has it there already");
                    }
                } else {
                    leftAlone.push_back(why);
                }
            }
        }
        aligned = followShownOrder(ctx, id(), m_shownIn, libraries, m_pioneerRoot, m_enginePath, m_playlist, MoveLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-move: \"" + m_filePath + "\" not moved in \"" + m_playlist + "\" there: " + why);
    }
    if (moved == 0 && aligned == 0 && pastOneOut) {
        ctx.log().record("playlist-move: \"" + m_filePath + "\" is where \"" + m_playlist
                         + "\" showed it, with what this save took out gone");
        return ChangeOutcome::success();
    }
    if (moved == 0 && aligned == 0) {
        ctx.log().record("playlist-move: \"" + m_filePath + "\" moved in \"" + m_playlist + "\" nowhere, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-move: moved \"" + m_filePath + "\" to position " + std::to_string(m_toIndex + 1) + " in \""
                     + m_playlist + "\" in " + std::to_string(moved) + " libraries"
                     + (aligned > 0 ? ", and put " + std::to_string(aligned) + " in the order shown" : std::string()));
    noteRowsNotTold(ctx, m_title, notTold.beside);
    return ChangeOutcome::success();
}

PlaceInPlaylistChange::PlaceInPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist,
                                             std::vector<std::string> files, int toIndex, QStringList libraries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_files(std::move(files)), m_toIndex(toIndex), m_libraries(std::move(libraries))
{
    if (m_files.empty() || m_toIndex < 0) {
        throw std::invalid_argument("PlaceInPlaylistChange: files and a place counted from 0 are required");
    }
}

bool PlaceInPlaylistChange::leaveOut(const std::string &file)
{
    const auto at = std::find(m_files.begin(), m_files.end(), file);
    if (at == m_files.end()) {
        return true;
    }
    if (m_files.size() == 1) {
        return false;
    }
    m_files.erase(at);
    return true;
}

QString PlaceInPlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("addcue:place-in-playlist:") + QString::fromStdString(playlist);
}

QString PlaceInPlaylistChange::id() const
{
    return idFor(m_playlist);
}

QString PlaceInPlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString PlaceInPlaylistChange::description() const
{
    return QStringLiteral("Move %1 tracks to position %2 in \"%3\"")
        .arg(m_files.size())
        .arg(m_toIndex + 1)
        .arg(QString::fromStdString(m_playlist));
}

QString PlaceInPlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString PlaceInPlaylistChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString PlaceInPlaylistChange::unit() const
{
    return QStringLiteral("playlist entries");
}

QString PlaceInPlaylistChange::verb() const
{
    return QStringLiteral("moved");
}

QStringList PlaceInPlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> PlaceInPlaylistChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, MoveLabel, /*writesMarks=*/false);
}

ChangeOutcome PlaceInPlaylistChange::apply(SaveContext &ctx)
{
    QStringList libraries;
    RowsNotTold notTold;
    try {
        libraries = onlyWhereItIs(ctx, id(), m_libraries, m_pioneerRoot, m_enginePath, m_playlist, m_only, MoveLabel);
        notTold = rowsNotTold(ctx, libraries, m_pioneerRoot, m_enginePath, m_files, MoveLabel);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!notTold.only.empty()) {
        return leftAloneNotTold(ctx, id(), QStringLiteral("The tracks were not moved in \"%1\"").arg(QString::fromStdString(m_playlist)),
                                notTold.only, QStringLiteral("move them again"));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    int moved = 0;
    std::vector<std::string> leftAlone;
    const std::string notAll = " playlist does not hold each of the files once";
    try {
        if (libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, MoveLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            const auto playlist = pdbPlaylistId(rows, m_playlist);
            std::vector<uint32_t> run;
            for (const std::string &file : m_files) {
                const auto ids = rows.trackIdsForFile(pioneer, file, &askWhoseRow(ctx));
                if (ids.size() == 1) {
                    run.push_back(ids.front());
                }
            }
            if (!playlist) {
                leftAlone.push_back("rekordbox has no such playlist");
            } else if (const auto order = run.size() == m_files.size()
                                              ? orderWithRunAt(rows.playlistTrackIds(*playlist), run, m_toIndex)
                                              : std::nullopt) {
                if (rows.reorderPlaylist(*playlist, *order)) {
                    rows.endEdit();
                    session.noteItemApplied();
                    ++moved;
                } else {
                    leftAlone.push_back("rekordbox has them there already");
                }
            } else {
                leftAlone.push_back("rekordbox's" + notAll);
            }
        }
        if (libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), MoveLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            requireOneOneLibraryPlaylist(writer, m_playlist);
            if (writer.playlistCountAtPath(m_playlist) == 0) {
                leftAlone.push_back("OneLibrary has no such playlist");
            } else {
                std::vector<int64_t> run;
                for (const std::string &file : m_files) {
                    try {
                        const auto ids = writer.contentIdsForFile(file);
                        if (ids.size() == 1) {
                            run.push_back(ids.front());
                        }
                    } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                        // Counted below: the run comes out short.
                    }
                }
                std::vector<int64_t> order;
                for (const auto &[content, sequence] : writer.playlistContent(m_playlist)) {
                    order.push_back(content);
                }
                if (const auto wanted =
                        run.size() == m_files.size() ? orderWithRunAt(order, run, m_toIndex) : std::nullopt) {
                    if (writer.reorderPlaylistContent(m_playlist, *wanted)) {
                        ++moved;
                    } else {
                        leftAlone.push_back("OneLibrary has them there already");
                    }
                } else {
                    leftAlone.push_back("OneLibrary's" + notAll);
                }
            }
        }
        if (libraries.contains(QStringLiteral("engine"))) {
            const std::string engine = m_enginePath.toStdString();
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, MoveLabel);
            const auto listId = engineListIdOf(session, m_playlist);
            if (!listId) {
                leftAlone.push_back("Engine has no such playlist");
            } else {
                std::vector<std::int64_t> run;
                for (const std::string &file : m_files) {
                    const auto ids = engineIdsOf(ctx, sharedEngineTrackFiles(ctx, session), file);
                    if (ids.size() == 1) {
                        run.push_back(ids.front());
                    }
                }
                const auto order = infrastructure::engine::engineTrackIdsInPlaylistById(session.writeRoot(), *listId);
                if (const auto wanted =
                        run.size() == m_files.size() ? orderWithRunAt(order, run, m_toIndex) : std::nullopt) {
                    // Engine orders by links: each of the run goes after
                    // the entry before it in the order wanted, or first.
                    bool any = false;
                    const auto first = std::find(wanted->begin(), wanted->end(), run.front());
                    std::optional<std::int64_t> after =
                        first == wanted->begin() ? std::nullopt : std::optional<std::int64_t>(*(first - 1));
                    for (const std::int64_t id : run) {
                        any = infrastructure::engine::moveInEnginePlaylistById(session.writeRoot(), *listId, id, after)
                              || any;
                        after = id;
                    }
                    if (any) {
                        session.noteItemApplied();
                        ++moved;
                    } else {
                        leftAlone.push_back(productName(domain::product_names::kEngineDj).toStdString() + " has them there already");
                    }
                } else {
                    leftAlone.push_back(productName(domain::product_names::kEngineDj).toStdString() + "'s" + notAll);
                }
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-place: " + std::to_string(m_files.size()) + " tracks not moved in \"" + m_playlist
                         + "\" there: " + why);
    }
    if (moved == 0) {
        ctx.log().record("playlist-place: " + std::to_string(m_files.size()) + " tracks moved in \"" + m_playlist
                         + "\" nowhere, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-place: moved " + std::to_string(m_files.size()) + " tracks to position "
                     + std::to_string(m_toIndex + 1) + " in \"" + m_playlist + "\" in " + std::to_string(moved)
                     + " libraries");
    noteRowsNotTold(ctx, QString::fromStdString(m_playlist), notTold.beside);
    return ChangeOutcome::success();
}

RenamePlaylistChange::RenamePlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string newName,
                                           QStringList libraries, std::vector<std::string> titles)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_newName(std::move(newName)), m_libraries(std::move(libraries)), m_titles(std::move(titles))
{
}

QString RenamePlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("addcue:rename-playlist:") + QString::fromStdString(playlist);
}

QString RenamePlaylistChange::id() const
{
    return idFor(m_playlist);
}

QString RenamePlaylistChange::playlistEdited() const
{
    return QString::fromStdString(m_playlist);
}

QString RenamePlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString RenamePlaylistChange::description() const
{
    return QStringLiteral("Rename the playlist \"%1\" to \"%2\"")
        .arg(QString::fromStdString(m_playlist), QString::fromStdString(m_newName));
}

QString RenamePlaylistChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString RenamePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString RenamePlaylistChange::verb() const
{
    return QStringLiteral("renamed");
}

QStringList RenamePlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> RenamePlaylistChange::filesToBackup(SaveContext &) const
{
    auto targets = backupsFor(m_libraries, m_pioneerRoot, m_enginePath, RenameLabel, /*writesMarks=*/true);
    // #361: a pairing's Engine path follows Engine's rename, and a folder's
    // where its child cannot be told (#411); the file is only ever changed
    // then, never made.
    if ((m_folder || m_libraries.contains(QStringLiteral("engine"))) && !m_pioneerRoot.isEmpty()
        && std::filesystem::exists(
            infrastructure::paths::stickPlaylistTracksChildren(pathFromUtf8(stickRootOfPioneer(m_pioneerRoot))))) {
        targets.push_back(tracksChildrenBackup(m_pioneerRoot, RenameLabel));
    }
    return targets;
}

ChangeOutcome RenamePlaylistChange::apply(SaveContext &ctx)
{
    if (m_newName.empty() || QString::fromStdString(m_newName).trimmed().toStdString() != m_newName
        || m_newName.find(';') != std::string::npos) {
        return ChangeOutcome::failure(QStringLiteral("\"%1\" is no playlist name: it must be non-empty, trimmed, "
                                                     "and hold no \";\".")
                                          .arg(QString::fromStdString(m_newName)));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    // No early "same name" skip from the string alone: renaming the top
    // level "Techno/House" to "House" spells "Techno/" + "House", the old
    // path, though the leaf really changes. Each library below computes the
    // new path from its own tree, whose parent links say where the last
    // segment starts (#317); where that is the old path there is nothing
    // to do in that library.
    //
    // Every library is checked before the first write (#331), so a library
    // that refuses never leaves the others renamed while the save says it
    // went through. Per library: no playlist at the old path, or the new
    // path is the old one: nothing to do there. Two at the old path, one at
    // the new path already, or (Engine) smart playlists filed under the old
    // path: the whole rename is refused, nothing written anywhere. The node
    // at the old path a folder (rekordbox, OneLibrary): left alone there,
    // said. Otherwise it is renamed, to the path worked out here.
    struct Plan
    {
        bool write = false;
        std::string renamed;
        std::vector<std::string> titles;  // OneLibrary, Engine: which playlist it is
        // Engine: `renamed` as titles, top level first (#324).
        std::vector<std::string> renamedTitles;
        uint32_t pdbId = 0;
        std::int64_t id = 0;  // Engine: Playlist.id; OneLibrary: the row's id
        // A folder rename (#405): its paired "<old> tracks" child (#361),
        // renamed "<new> tracks" with it. 0: none to rename.
        std::int64_t tracksChildId = 0;
    };
    Plan pdbPlan;
    Plan oneLibraryPlan;
    Plan enginePlan;
    std::vector<std::string> refused;
    std::vector<std::string> leftAlone;
    // The libraries where the node at the old path is a folder: not the
    // playlist Browse renames, so it keeps its name there.
    QStringList folders;
    // Whether a library with `atOld` playlists at the old path and `atNew`
    // at `renamed` has anything to do (refusals and nothing-to-do said).
    // Nor those where it is another playlist that only reads the same.
    QStringList others;
    // A folder rename: the libraries whose paired "<old> tracks" child
    // keeps its name, the new one taken in the folder already.
    QStringList leftAloneTracksChild;
    // ... and those where its rename wrote nothing.
    QStringList childKeptItsName;
    const std::string oldChildName = m_titles.empty() ? std::string() : domain::playlistTracksChildName(m_titles.back());
    const std::string newChildName = domain::playlistTracksChildName(m_newName);
    const auto check = [&](const std::string &library, const char *id, const std::vector<std::string> &titles,
                           const std::string &renamed, int atOld, int atNew, bool isFolder, bool newIsFolder) {
        if (atOld == 0) {
            leftAlone.push_back(library + " has no such playlist");
            return false;
        }
        if (!m_titles.empty() && titles != m_titles) {
            leftAlone.push_back(library + "'s \"" + m_playlist + "\" is another playlist, of other folders and name");
            others << QString::fromLatin1(id);
            return false;
        }
        if (renamed == m_playlist) {
            leftAlone.push_back(library + " has it by that name already");
            return false;
        }
        if (atOld > 1) {
            // A folder at the old path is worded as one, not as a playlist.
            refused.push_back(library + " has " + std::to_string(atOld)
                              + (isFolder ? " folders or playlists named \"" : " playlists named \"") + m_playlist
                              + "\"; rename all but one of them first");
            return false;
        }
        if (isFolder) {
            leftAlone.push_back(library + "'s \"" + m_playlist
                                + (m_folder ? "\" is a playlist, not a folder" : "\" is a folder, not a playlist"));
            return false;
        }
        if (atNew > 0) {
            refused.push_back(library + (newIsFolder ? " has a folder \"" : " has a playlist \"") + renamed
                              + "\" already");
            return false;
        }
        return true;
    };
    int done = 0;
    try {
        if (m_libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, RenameLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            const auto nodes = nodesToRename(rows.playlistTree(), m_playlist, m_titles);
            const std::vector<std::string> titles = nodes.empty() ? std::vector<std::string>() : nodes.front().second;
            pdbPlan.renamed = renamedPathOf(titles, m_newName);
            // The other kind than the one renamed: left alone there.
            const bool isFolder = !nodes.empty() && nodes.front().first.isFolder != m_folder;
            pdbPlan.write = check("rekordbox", "rekordbox", titles, pdbPlan.renamed, static_cast<int>(nodes.size()),
                                  static_cast<int>(pdbPlaylistIds(rows, pdbPlan.renamed).size()), isFolder,
                                  folderAt(rows.playlistTree(), pdbPlan.renamed));
            pdbPlan.pdbId = nodes.empty() ? 0 : nodes.front().first.id;
            if (isFolder && nodes.size() == 1 && pdbPlan.renamed != m_playlist && !others.contains(QStringLiteral("rekordbox"))) {
                folders << QStringLiteral("rekordbox");
            }
        }
        if (m_libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), RenameLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            const auto nodes = nodesToRename(writer.playlistTree(), m_playlist, m_titles);
            const int atOld = static_cast<int>(nodes.size());
            oneLibraryPlan.titles = nodes.empty() ? std::vector<std::string>() : nodes.front().second;
            oneLibraryPlan.id = nodes.empty() ? 0 : nodes.front().first.id;
            oneLibraryPlan.renamed = renamedPathOf(oneLibraryPlan.titles, m_newName);
            const bool isFolder = !nodes.empty() && nodes.front().first.isFolder != m_folder;
            oneLibraryPlan.write = check("OneLibrary", "onelibrary", oneLibraryPlan.titles, oneLibraryPlan.renamed, atOld,
                                         writer.playlistCountAtPath(oneLibraryPlan.renamed), isFolder,
                                         folderAt(writer.playlistTree(), oneLibraryPlan.renamed));
            if (isFolder && atOld == 1 && oneLibraryPlan.renamed != m_playlist && !others.contains(QStringLiteral("onelibrary"))) {
                folders << QStringLiteral("onelibrary");
            }
        }
        if (m_libraries.contains(QStringLiteral("engine"))) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, RenameLabel);
            const std::string root = session.writeRoot();
            // The playlists spelling the old path, by id: the titles and
            // the smart-playlist guard below come from the one row, never
            // from cutting the spelled path at a "/" (#324).
            // Or the one the titles name, where they are known.
            auto engineIds = m_titles.empty() ? std::vector<std::int64_t>()
                                              : djsEnginePlaylistsByTitles(session, m_titles);
            if (engineIds.empty()) {
                engineIds = djsEnginePlaylistsAtPath(session, m_playlist);
            }
            const int atOld = static_cast<int>(engineIds.size());
            std::vector<std::string> engineTitles;
            if (atOld == 0) {
                // Nothing is there: check() says so, and no new path is
                // guessed from the string (#324).
            } else if (atOld == 1) {
                engineTitles = infrastructure::engine::enginePlaylistTitlesOfId(root, engineIds.front());
                enginePlan.titles = engineTitles;
                enginePlan.renamedTitles = engineTitles;
                enginePlan.renamedTitles.back() = m_newName;
                enginePlan.id = engineIds.front();
                for (size_t i = 0; i < enginePlan.renamedTitles.size(); ++i) {
                    enginePlan.renamed += (i ? "/" : "") + enginePlan.renamedTitles[i];
                }
            } else {
                // Several spell it, and none is the one asked for where its
                // titles are known: no spelling of the new path is guessed.
            }
            enginePlan.write = check("Engine DJ", "engine", engineTitles, enginePlan.renamed, atOld,
                                     infrastructure::engine::enginePlaylistCountAtPath(root, enginePlan.renamed), false,
                                     false);
            if (enginePlan.write) {
                // What renameEnginePlaylistById would throw on while writing:
                // said now, before anything is written (#331).
                if (const std::string why = infrastructure::engine::engineRenameRefusalById(root, engineIds.front(), enginePlan.renamedTitles);
                    !why.empty()) {
                    refused.push_back("Engine DJ " + why);
                    enginePlan.write = false;
                }
            }
            if (enginePlan.write) {
                // Engine files a smart playlist by its parent's path, which
                // renameEnginePlaylistById does not follow: renamed, they would
                // point at a path that is gone.
                if (const int smart = infrastructure::engine::engineSmartlistsFiledUnder(root, engineIds.front()); smart > 0) {
                    refused.push_back(smartlistsRefusal(smart));
                    enginePlan.write = false;
                }
            }
        }
        if (!refused.empty()) {
            std::string joined;
            for (const auto &why : refused) {
                ctx.log().record("playlist-rename: not renamed in \"" + m_playlist + "\" anywhere: " + why);
                joined += (joined.empty() ? "" : "; ") + why;
            }
            return ChangeOutcome::failure(QStringLiteral("\"%1\" is not renamed: %2.")
                                              .arg(QString::fromStdString(m_playlist), QString::fromStdString(joined)));
        }
        // #361: the pairings of the Engine playlist renamed, and of those
        // inside it, follow it to its new path; a folder's paired "<old>
        // tracks" child takes the new name with it (#405). Read before the
        // first write, so a list Seabass cannot read changes nothing.
        std::optional<TracksChildren> children;
        if ((enginePlan.write || (m_folder && (pdbPlan.write || oneLibraryPlan.write))) && !m_pioneerRoot.isEmpty()
            && std::filesystem::exists(
                infrastructure::paths::stickPlaylistTracksChildren(pathFromUtf8(stickRootOfPioneer(m_pioneerRoot))))) {
            children = tracksChildrenOf(ctx, stickRootOfPioneer(m_pioneerRoot));
        }
        // The child of `folderId` the pairing of `format` names, still a
        // playlist in it by the name Seabass gave it: renamed along when no
        // other playlist of the folder has the new name, else left, said.
        const auto tracksChildToRename = [&](const char *format, const auto &tree, std::int64_t folderId) -> std::int64_t {
            if (!m_folder || !children || folderId == 0 || oldChildName.empty()) {
                return 0;
            }
            const domain::PlaylistTracksChild *pair = domain::pairedChildOf(children->pairs, format, folderId);
            if (!pair) {
                return 0;
            }
            const auto child = std::find_if(tree.begin(), tree.end(), [&](const auto &n) {
                return static_cast<std::int64_t>(n.id) == pair->childId
                       && static_cast<std::int64_t>(n.parentId) == folderId && !n.isFolder && n.name == oldChildName;
            });
            if (child == tree.end()) {
                return 0;
            }
            if (std::any_of(tree.begin(), tree.end(), [&](const auto &n) {
                    return static_cast<std::int64_t>(n.parentId) == folderId && n.name == newChildName;
                })) {
                leftAloneTracksChild << QString::fromLatin1(format);
                return 0;
            }
            return pair->childId;
        };
        if (pdbPlan.write) {
            pdbPlan.tracksChildId = tracksChildToRename(
                "rekordbox",
                sharedPdbRows(ctx, sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, RenameLabel)).playlistTree(),
                pdbPlan.pdbId);
        }
        if (oneLibraryPlan.write) {
            oneLibraryPlan.tracksChildId =
                tracksChildToRename("onelibrary", sharedOneLibraryWriter(ctx, pioneer).playlistTree(), oneLibraryPlan.id);
        }
        // #411: as for a folder moved: the pairings whose child cannot be told
        // once the folder has its new name take that path. Asked before the
        // first write.
        bool childrenFollow = false;
        std::set<std::pair<std::string, std::int64_t>> foldersEdited;
        if (m_folder && children && hasEngineDatabase(m_enginePath.toStdString())) {
            const std::string stickRoot = stickRootOfPioneer(m_pioneerRoot);
            std::vector<FolderEdit> edits;
            const auto edit = [&](const char *format, std::int64_t folderId, std::int64_t childId,
                                  std::vector<PioneerPlaylistNode> tree,
                                  std::function<std::vector<std::string>(std::int64_t)> filesOf) {
                FolderEdit made{format, tree, std::move(tree), {folderId}, std::move(filesOf)};
                for (auto &node : made.after) {
                    node.name = node.id == folderId ? m_newName : childId != 0 && node.id == childId ? newChildName : node.name;
                }
                for (bool more = true; more;) {
                    more = false;
                    for (const auto &node : made.before) {
                        more = (made.folders.contains(node.parentId) && made.folders.insert(node.id).second) || more;
                    }
                }
                edits.push_back(std::move(made));
            };
            if (pdbPlan.write) {
                const auto &rows =
                    sharedPdbRows(ctx, sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, RenameLabel));
                edit("rekordbox", pdbPlan.pdbId, pdbPlan.tracksChildId, pioneerTreeOf(rows.playlistTree()),
                     [&rows, stickRoot](std::int64_t id) {
                         return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(id));
                     });
            }
            if (oneLibraryPlan.write) {
                auto &writer = sharedOneLibraryWriter(ctx, pioneer);
                edit("onelibrary", oneLibraryPlan.id, oneLibraryPlan.tracksChildId, pioneerTreeOf(writer.playlistTree()),
                     [&writer, stickRoot](std::int64_t id) { return oneLibraryPlaylistFiles(writer, stickRoot, id); });
            }
            for (const FolderEdit &e : edits) {
                for (const auto id : e.folders) {
                    foldersEdited.insert({e.format, id});
                }
            }
            const EngineTitlesChange engineEdit{enginePlan.titles, enginePlan.renamedTitles};
            const auto unclear = unclearTracksChildren(ctx, m_enginePath.toStdString(), children->pairs, edits,
                                                       enginePlan.write ? &engineEdit : nullptr);
            for (auto &p : children->pairs) {
                if (const auto to = unclear.find({p.format, p.folderId}); to != unclear.end() && p.enginePath != to->second) {
                    p.enginePath = to->second;
                    childrenFollow = true;
                }
            }
        }
        std::set<std::pair<std::string, std::int64_t>> stay;
        if (enginePlan.write && children && !children->pairs.empty()) {
            const EngineTitlesChange engineEdit{enginePlan.titles, enginePlan.renamedTitles};
            const std::string root =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, RenameLabel).writeRoot();
            std::map<std::int64_t, std::string> next;
            for (const auto &list : infrastructure::engine::listEnginePlaylists(root)) {
                next[list.id] = joinedTitles(engineEdit.after(list.titles));
            }
            stay = pairingsThatStay(ctx, pioneer, m_enginePath.toStdString(), children->pairs, engineEdit,
                                    [&](const domain::PlaylistTracksChild &p) {
                                        const auto to = next.find(p.engineId);
                                        return to == next.end() || foldersEdited.contains({p.format, p.folderId})
                                                   ? std::string() : to->second;
                                    });
        }
        if (pdbPlan.write) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, RenameLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            if (rows.renamePlaylist(pdbPlan.pdbId, m_newName, /*titleMayHoldSlash=*/true)) {
                if (pdbPlan.tracksChildId != 0) {
                    if (rows.renamePlaylist(static_cast<std::uint32_t>(pdbPlan.tracksChildId), newChildName,
                                            /*titleMayHoldSlash=*/true)) {
                        ctx.log().record("playlist-rename: rekordbox: \"" + oldChildName + "\" renamed \""
                                         + newChildName + "\" with its folder");
                    } else {
                        childKeptItsName << QStringLiteral("rekordbox");
                    }
                }
                rows.endEdit();
                session.noteItemApplied();
                ++done;
            }
        }
        if (oneLibraryPlan.write) {
            const auto path = domain::PlaylistPath::of(oneLibraryPlan.titles);
            if (!path) {
                throw std::runtime_error("OneLibrary's playlist \"" + m_playlist + "\" has a folder without a name");
            }
            if (sharedOneLibraryWriter(ctx, pioneer).renamePlaylist(*path, m_newName)) {
                ++done;
                // By the row the pairing names: a second "<old> tracks"
                // beside it would make its titles name two (#405).
                if (oneLibraryPlan.tracksChildId != 0) {
                    if (sharedOneLibraryWriter(ctx, pioneer).renamePlaylistById(oneLibraryPlan.tracksChildId,
                                                                                newChildName)) {
                        ctx.log().record("playlist-rename: OneLibrary: \"" + oldChildName + "\" renamed \""
                                         + newChildName + "\" with its folder");
                    } else {
                        childKeptItsName << QStringLiteral("onelibrary");
                    }
                }
            }
        }
        if (enginePlan.write) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, RenameLabel);
            std::vector<std::string> notes;
            const std::string root = session.writeRoot();
            const bool renamed = infrastructure::engine::renameEnginePlaylistById(
                root, enginePlan.id, enginePlan.renamedTitles,
                &notes);
            for (const auto &line : notes) {
                ctx.log().record("playlist-rename: Engine: " + line);
            }
            if (renamed) {
                session.noteItemApplied();
                ++done;
                // A marked folder renamed here keeps its mark, with the
                // title the save left on the row.
                refreshEngineFolderMarksAfterTreeEdit(ctx, m_enginePath.toStdString(), root, RenameLabel,
                                                       "renaming \"" + m_playlist + "\" in Engine",
                                                       {enginePlan.id});
                if (children) {
                    // By the Engine playlist each pairing names: the one
                    // renamed, or one in it, takes its path now. Never by
                    // spelling: a top-level "Box/x" is not in "Box" (#324).
                    // Not where only its id would say so (#420).
                    for (auto &p : children->pairs) {
                        if (stay.contains({p.format, p.folderId})) {
                            continue;
                        }
                        std::vector<std::string> now;
                        try {
                            now = infrastructure::engine::enginePlaylistTitlesOfId(root, p.engineId);
                        } catch (const std::exception &) {
                            continue;  // gone: the pairing is for Sync to settle
                        }
                        if (now.size() >= enginePlan.renamedTitles.size()
                            && std::equal(enginePlan.renamedTitles.begin(), enginePlan.renamedTitles.end(), now.begin())
                            && p.enginePath != joinedTitles(now)) {
                            p.enginePath = joinedTitles(now);
                            childrenFollow = true;
                        }
                    }
                }
            }
        }
        if (childrenFollow) {
            ctx.log().record("playlist-rename: \"" + m_playlist + "\" pairing with its Engine playlist follows it");
            stageTracksChildren(ctx, stickRootOfPioneer(m_pioneerRoot), std::move(children->pairs));
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-rename: not renamed in \"" + m_playlist + "\" there: " + why);
    }
    folders = leftAloneIn(folders, m_leftOutFolders);
    if (!folders.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      (m_folder ? QStringLiteral("\"%1\" was not renamed in %2: there it is a playlist, not a "
                                                 "folder, and it keeps its name.")
                                : QStringLiteral("\"%1\" was not renamed in %2: there it is a folder, not a playlist, "
                                                 "and it keeps its name."))
                          .arg(QString::fromStdString(m_playlist), spokenLibraries(folders)));
    }
    if (!childKeptItsName.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("In %1 \"%2\" keeps its name inside the renamed folder: Seabass could not rename "
                                     "it \"%3\". Rename it in Browse.")
                          .arg(spokenLibraries(childKeptItsName), QString::fromStdString(oldChildName),
                               QString::fromStdString(newChildName)));
    }
    if (!leftAloneTracksChild.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("In %1 \"%2\" keeps its name inside the renamed folder: the folder holds a "
                                     "playlist \"%3\" already. Rename one of the two in Browse.")
                          .arg(spokenLibraries(leftAloneTracksChild), QString::fromStdString(oldChildName),
                               QString::fromStdString(newChildName)));
    }
    others = leftAloneIn(others, m_leftOutOthers);
    if (!others.isEmpty()) {
        noteLeftAlone(ctx, id(),
                      QStringLiteral("\"%1\" was not renamed in %2: there it is another playlist, with other folders "
                                     "and another name that only read the same, and it keeps its name.")
                          .arg(QString::fromStdString(m_playlist), spokenLibraries(others)));
    }
    if (done == 0) {
        ctx.log().record("playlist-rename: \"" + m_playlist + "\" renamed nowhere, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-rename: renamed \"" + m_playlist + "\" to \"" + m_newName + "\" in " + std::to_string(done)
                     + " libraries");
    return ChangeOutcome::success();
}

namespace
{
std::string folderPathOf(const std::vector<std::string> &titles)
{
    std::string path;
    for (const auto &t : titles) {
        path += (path.empty() ? "" : "/") + t;
    }
    return path;
}
} // namespace

RenameFolderChange::RenameFolderChange(QString pioneerRoot, QString enginePath, std::vector<std::string> titles,
                                       std::string newName, QStringList libraries)
    : RenamePlaylistChange(std::move(pioneerRoot), std::move(enginePath), folderPathOf(titles), std::move(newName),
                           std::move(libraries), titles)
{
    m_folder = true;
}

QString RenameFolderChange::idFor(const std::string &folder)
{
    return QStringLiteral("addcue:rename-folder:") + QString::fromStdString(folder);
}

QString RenameFolderChange::id() const
{
    return idFor(m_playlist);
}

QString RenameFolderChange::description() const
{
    return QStringLiteral("Rename the folder \"%1\" to \"%2\"")
        .arg(QString::fromStdString(m_playlist), QString::fromStdString(m_newName));
}

QString RenameFolderChange::unit() const
{
    return QStringLiteral("folders");
}

namespace
{

constexpr const char *TreeMoveLabel = "playlist-tree-move";
constexpr const char *FolderLabel = "folder-create";
constexpr const char *FolderDeleteLabel = "folder-delete";

// Titles as a person reads them: "Folder/List", "the top level" for none.
std::string spokenTitles(const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return "the top level";
    }
    std::string out;
    for (const auto &t : titles) {
        out += (out.empty() ? "" : "/") + t;
    }
    return out;
}

// A folder or playlist name Seabass writes into every library: non-empty,
// trimmed, without the "/" paths are joined with or Engine's ";".
bool writableName(const std::string &name)
{
    return !name.empty() && QString::fromStdString(name).trimmed().toStdString() == name
           && name.find_first_of("/;") == std::string::npos;
}

// Where one library moves the node, once every check has passed.
struct MovePlan
{
    bool write = false;
    // The node moved is a folder (rekordbox, OneLibrary).
    bool isFolder = false;
    // The ids of the node moved and of every node inside it (rekordbox,
    // OneLibrary): the folders whose pairings move along.
    std::set<std::int64_t> subtree;
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::optional<std::int64_t> beforeId;
};

}  // namespace

MovePlaylistChange::MovePlaylistChange(QString pioneerRoot, QString enginePath, std::vector<std::string> playlist,
                                       std::vector<std::string> parent, std::string before, QStringList libraries,
                                       int staging)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_parent(std::move(parent)), m_before(std::move(before)), m_libraries(std::move(libraries)), m_staging(staging)
{
}

QString MovePlaylistChange::idFor(const std::vector<std::string> &playlist, int staging)
{
    QStringList titles;
    for (const auto &t : playlist) {
        titles << QString::fromStdString(t);
    }
    QString id = QStringLiteral("addcue:move-playlist-node:") + titles.join(QLatin1Char('/'));
    if (staging > 0) {
        id += PlaylistFileSeparator + QStringLiteral("#") + QString::number(staging);
    }
    return id;
}

QStringList MovePlaylistChange::playlistNamesMade() const
{
    if (m_playlist.empty() || std::vector<std::string>(m_playlist.begin(), m_playlist.end() - 1) == m_parent) {
        return {};  // placed anew in its own folder: it keeps its path
    }
    std::vector<std::string> titles = m_parent;
    titles.push_back(m_playlist.back());
    return {QString::fromStdString(joinedTitles(titles))};
}

QStringList RenamePlaylistChange::playlistNamesMade() const
{
    if (m_titles.empty()) {
        // By spelling, for a staging check where a doubt refuses.
        const auto slash = m_playlist.rfind('/');  // path-ok: a staging check, a doubt refuses
        return {QString::fromStdString((slash == std::string::npos ? std::string() : m_playlist.substr(0, slash + 1))
                                       + m_newName)};
    }
    std::vector<std::string> titles = m_titles;
    titles.back() = m_newName;
    return {QString::fromStdString(joinedTitles(titles))};
}

QStringList MovePlaylistChange::playlistNamesReliedOn() const
{
    const auto joined = [](const std::vector<std::string> &titles) {
        QStringList parts;
        for (const auto &t : titles) {
            parts << QString::fromStdString(t);
        }
        return parts.join(QLatin1Char('/'));
    };
    QStringList names;
    if (m_playlist.empty()) {
        return names;
    }
    // The node, the folder it goes into, and the names it takes there: its
    // own and the sibling it lands before.
    const QString parent = joined(m_parent);
    const QString prefix = parent.isEmpty() ? QString() : parent + QLatin1Char('/');
    names << joined(m_playlist) << prefix + QString::fromStdString(m_playlist.back());
    if (!parent.isEmpty()) {
        names << parent;
    }
    if (!m_before.empty()) {
        names << prefix + QString::fromStdString(m_before);
    }
    return names;
}

QString MovePlaylistChange::id() const
{
    return idFor(m_playlist, m_staging);
}

QString MovePlaylistChange::owner() const
{
    return QStringLiteral("addcue");
}

QString MovePlaylistChange::description() const
{
    const QString name = QString::fromStdString(spokenTitles(m_playlist));
    const QString where = m_parent.empty() ? QStringLiteral("the top level")
                                           : QStringLiteral("\"%1\"").arg(QString::fromStdString(spokenTitles(m_parent)));
    if (m_before.empty()) {
        return QStringLiteral("Move \"%1\" to the end of %2").arg(name, where);
    }
    return QStringLiteral("Move \"%1\" in %2, before \"%3\"").arg(name, where, QString::fromStdString(m_before));
}

QString MovePlaylistChange::subject() const
{
    return QString::fromStdString(spokenTitles(m_playlist));
}

QString MovePlaylistChange::playlistEdited() const
{
    return QString::fromStdString(spokenTitles(m_playlist));
}

QString MovePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString MovePlaylistChange::verb() const
{
    return QStringLiteral("moved");
}

QStringList MovePlaylistChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> MovePlaylistChange::filesToBackup(SaveContext &) const
{
    auto targets = backupsFor(m_libraries, m_pioneerRoot, m_enginePath, TreeMoveLabel, /*writesMarks=*/true);
    // #361: a Pioneer folder's pairing with its "<name> tracks" playlist
    // follows the folder, or goes with it.
    // Moved in Engine only, a pairing's Engine path follows: the file is
    // only ever changed then, never made.
    if (m_libraries.contains(QStringLiteral("rekordbox")) || m_libraries.contains(QStringLiteral("onelibrary"))
        || (m_libraries.contains(QStringLiteral("engine")) && !m_pioneerRoot.isEmpty()
            && std::filesystem::exists(infrastructure::paths::stickPlaylistTracksChildren(
                pathFromUtf8(stickRootOfPioneer(m_pioneerRoot)))))) {
        targets.push_back(tracksChildrenBackup(m_pioneerRoot, TreeMoveLabel));
    }
    return targets;
}

namespace
{
// `spelled`: every node of one library, its id and its path. The path of
// a node outside `moving` that reads as one inside it would, once the
// paths under `from` are under `to`; empty when none does. Two titles
// apart may read the same ("A/B", and B in the folder A), and no library
// may be left with both (#324).
std::string readsAsMoved(const std::vector<std::pair<std::int64_t, std::string>> &spelled,
                         const std::set<std::int64_t> &moving, const std::string &from, const std::string &to)
{
    std::set<std::string> outside;
    for (const auto &[id, path] : spelled) {
        if (!moving.contains(id)) {
            outside.insert(path);
        }
    }
    for (const auto &[id, path] : spelled) {
        if (moving.contains(id) && path.size() >= from.size()) {
            if (const auto same = outside.find(to + path.substr(from.size())); same != outside.end()) {
                return *same;
            }
        }
    }
    return {};
}

template<typename Node>
std::vector<std::pair<std::int64_t, std::string>> idsAndPaths(const std::vector<Node> &tree)
{
    std::vector<std::pair<std::int64_t, std::string>> out;
    for (const auto &[node, spelled] : spelledPaths(tree)) {
        out.emplace_back(static_cast<std::int64_t>(node.id), spelled);
    }
    return out;
}

std::string readsTheSame(const std::string &library, const std::string &path)
{
    return library + " already has a playlist or folder that reads \"" + path + "\"; rename one of them first";
}
}  // namespace

ChangeOutcome MovePlaylistChange::apply(SaveContext &ctx)
{
    const std::string name = spokenTitles(m_playlist);
    if (m_playlist.empty()) {
        return ChangeOutcome::failure(QStringLiteral("No playlist was named to move."));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string title = m_playlist.back();
    const std::string target = spokenTitles(m_parent);
    std::vector<std::string> movedTitles = m_parent;
    movedTitles.push_back(title);
    const std::string movedTo = joinedTitles(movedTitles);
    // Every library is checked before the first write (#331): one refusal
    // and nothing is written anywhere.
    std::vector<std::string> refused;
    std::vector<std::string> leftAlone;
    // How many libraries looked, and how many of them lack the playlist:
    // moved nowhere because no library has it is a failure, so nothing
    // staged after it, named by the tree it would have left, runs.
    int looked = 0;
    int lacking = 0;
    // A library's own refusal already says the target is a playlist.
    bool playlistSaid = false;
    // A rekordbox or OneLibrary tree (both nodes have id, parentId,
    // isFolder, name): the node, the target folder and the sibling to land
    // before, each found by titles, never by a spelled path.
    const auto planTree = [&](const std::string &library, const auto &tree) {
        MovePlan plan;
        ++looked;
        const auto nodes = playlistNodesByTitles(tree, m_playlist);
        if (nodes.empty()) {
            ++lacking;
            leftAlone.push_back(library + " has no such playlist");
            return plan;
        }
        if (nodes.size() > 1) {
            refused.push_back(library + " has " + std::to_string(nodes.size()) + " of that name in one folder; rename "
                              + "all but one of them first");
            return plan;
        }
        plan.id = static_cast<std::int64_t>(nodes.front().id);
        plan.isFolder = nodes.front().isFolder;
        plan.subtree.insert(plan.id);
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto &node : tree) {
                if (plan.subtree.count(static_cast<std::int64_t>(node.parentId)) > 0
                    && plan.subtree.insert(static_cast<std::int64_t>(node.id)).second) {
                    grew = true;
                }
            }
        }
        if (!m_parent.empty()) {
            const auto parents = playlistNodesByTitles(tree, m_parent);
            if (parents.empty()) {
                refused.push_back(library + " has no folder \"" + target + "\" to move it into; create that folder "
                                  + "there first");
                return plan;
            }
            if (parents.size() > 1) {
                refused.push_back(library + " has " + std::to_string(parents.size()) + " folders named \"" + target
                                  + "\"; rename all but one of them first");
                return plan;
            }
            if (!parents.front().isFolder) {
                refused.push_back(library + "'s \"" + target + "\" is a playlist, not a folder, so nothing can go "
                                  + "inside it; choose a folder");
                playlistSaid = true;
                return plan;
            }
            plan.parentId = static_cast<std::int64_t>(parents.front().id);
            // Walking up from the target: meeting the node means the
            // target is the node or lies inside it.
            std::int64_t up = plan.parentId;
            for (size_t steps = 0; up != 0 && steps <= tree.size(); ++steps) {
                if (up == plan.id) {
                    refused.push_back("a folder cannot go inside itself or one of its own folders; choose a "
                                      "folder outside it");
                    return plan;
                }
                const auto it = std::find_if(tree.begin(), tree.end(),
                                             [&](const auto &n) { return static_cast<std::int64_t>(n.id) == up; });
                up = it == tree.end() ? 0 : static_cast<std::int64_t>(it->parentId);
            }
        }
        for (const auto &n : tree) {
            if (static_cast<std::int64_t>(n.parentId) == plan.parentId && n.name == title
                && static_cast<std::int64_t>(n.id) != plan.id) {
                refused.push_back(library + " already has a \"" + title + "\" in " + (m_parent.empty() ? "" : "\"")
                                  + target + (m_parent.empty() ? "" : "\"") + "; rename one of them first");
                return plan;
            }
        }
        if (static_cast<std::int64_t>(nodes.front().parentId) != plan.parentId) {
            if (const std::string same = readsAsMoved(idsAndPaths(tree), plan.subtree, name, movedTo); !same.empty()) {
                refused.push_back(readsTheSame(library, same));
                return plan;
            }
        }
        if (!m_before.empty()) {
            std::vector<std::int64_t> before;
            for (const auto &n : tree) {
                if (static_cast<std::int64_t>(n.parentId) == plan.parentId && n.name == m_before) {
                    before.push_back(static_cast<std::int64_t>(n.id));
                }
            }
            if (before.empty()) {
                refused.push_back(library + " has no \"" + m_before + "\" in " + (m_parent.empty() ? "" : "\"")
                                  + target + (m_parent.empty() ? "" : "\"") + " to place it before; the lists "
                                  + "differ there, so place it last or next to another one");
                return plan;
            }
            if (before.size() > 1) {
                refused.push_back(library + " has " + std::to_string(before.size()) + " named \"" + m_before
                                  + "\" there; rename all but one of them first");
                return plan;
            }
            if (before.front() == plan.id) {
                leftAlone.push_back(library + " has it in that place already");
                return plan;
            }
            plan.beforeId = before.front();
        }
        plan.write = true;
        return plan;
    };
    // What rekordbox's or OneLibrary's tree calls the target: their flag
    // decides what an empty Engine row of those titles is. The library
    // that names it a playlist names which.
    std::string playlistElsewhere;
    const auto noteFolder = [&](const std::string &library, const auto &tree) {
        if (m_parent.empty()) {
            return;
        }
        const auto parents = playlistNodesByTitles(tree, m_parent);
        if (parents.size() == 1 && !parents.front().isFolder && playlistElsewhere.empty()) {
            playlistElsewhere = library;
        }
    };
    MovePlan pdbPlan;
    MovePlan oneLibraryPlan;
    MovePlan enginePlan;
    int done = 0;
    try {
        if (m_libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, TreeMoveLabel);
            const auto &tree = sharedPdbRows(ctx, session).playlistTree();
            pdbPlan = planTree("rekordbox", tree);
            noteFolder("rekordbox", tree);
        }
        if (m_libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), TreeMoveLabel);
            const auto &tree = sharedOneLibraryWriter(ctx, pioneer).playlistTree();
            oneLibraryPlan = planTree("OneLibrary", tree);
            noteFolder("OneLibrary", tree);
        }
        if (m_libraries.contains(QStringLiteral("engine"))) {
            namespace engine = infrastructure::engine;
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, TreeMoveLabel);
            const std::string root = session.writeRoot();
            MovePlan &plan = enginePlan;
            const auto ids = djsEnginePlaylistsByTitles(session, m_playlist);
            const auto inTarget = [&](const std::string &leaf) {
                auto titles = m_parent;
                titles.push_back(leaf);
                return djsEnginePlaylistsByTitles(session, titles);
            };
            const std::string where = m_parent.empty() ? target : "\"" + target + "\"";
            ++looked;
            if (ids.empty()) {
                ++lacking;
                leftAlone.push_back("Engine DJ has no such playlist");
            } else if (ids.size() > 1) {
                refused.push_back("Engine DJ has " + std::to_string(ids.size()) + " of that name in one folder; "
                                  + "rename all but one of them first");
            } else {
                plan.id = ids.front();
                plan.write = true;
                if (!m_parent.empty()) {
                    const auto parents = djsEnginePlaylistsByTitles(session, m_parent);
                    const bool inside = m_parent.size() >= m_playlist.size()
                                        && std::equal(m_playlist.begin(), m_playlist.end(), m_parent.begin());
                    if (parents.empty()) {
                        refused.push_back("Engine DJ has no folder \"" + target + "\" to move it into; create that "
                                          + "folder there first");
                    } else if (parents.size() > 1) {
                        refused.push_back("Engine DJ has " + std::to_string(parents.size()) + " folders named \""
                                          + target + "\"; rename all but one of them first");
                    } else if (inside) {
                        refused.push_back("a folder cannot go inside itself or one of its own folders; choose a "
                                          "folder outside it");
                    } else {
                        // Engine has no folder type. A row holding tracks
                        // is a playlist, and one holding playlists too is
                        // a mix Seabass leaves as it is. An empty row is
                        // what rekordbox or OneLibrary call it, else
                        // undecided until the first thing goes in.
                        const bool children = !engine::enginePlaylistPathsBelowId(root, parents.front()).empty();
                        const bool tracks = !engine::engineTrackIdsInPlaylistById(root, parents.front()).empty();
                        if (tracks && !children) {
                            refused.push_back("Engine DJ's \"" + target + "\" is a playlist with tracks, not a "
                                              + "folder, so nothing can go inside it; choose a folder");
                        } else if (tracks) {
                            refused.push_back("Engine DJ's \"" + target + "\" holds tracks as well as playlists, and "
                                              + "Seabass leaves such a row as it is; choose a folder");
                        } else if (!children && !playlistElsewhere.empty()) {
                            if (!playlistSaid) {
                                refused.push_back(playlistElsewhere + " has \"" + target + "\" as a playlist, and that "
                                                  + "decides for Engine DJ's empty \"" + target
                                                  + "\"; choose a folder");
                            }
                        } else {
                            plan.parentId = parents.front();
                        }
                    }
                    plan.write = plan.write && plan.parentId != 0;
                }
                if (plan.write) {
                    for (const std::int64_t other : inTarget(title)) {
                        if (other != plan.id) {
                            refused.push_back("Engine DJ already has a \"" + title + "\" in " + where
                                              + "; rename one of them first");
                            plan.write = false;
                        }
                    }
                }
                if (plan.write && !m_before.empty()) {
                    const auto before = inTarget(m_before);
                    if (before.empty()) {
                        refused.push_back("Engine DJ has no \"" + m_before + "\" in " + where + " to place it "
                                          + "before; the lists differ there, so place it last or next to another one");
                        plan.write = false;
                    } else if (before.size() > 1) {
                        refused.push_back("Engine DJ has " + std::to_string(before.size()) + " named \"" + m_before
                                          + "\" there; rename all but one of them first");
                        plan.write = false;
                    } else if (before.front() == plan.id) {
                        leftAlone.push_back("Engine DJ has it in that place already");
                        plan.write = false;
                    } else {
                        plan.beforeId = before.front();
                    }
                }
                const std::vector<std::string> oldParent(
                    m_playlist.empty() ? std::vector<std::string>()
                                       : std::vector<std::string>(m_playlist.begin(), m_playlist.end() - 1));
                if (plan.write && oldParent != m_parent) {
                    std::vector<std::pair<std::int64_t, std::string>> spelled;
                    std::set<std::int64_t> moving;
                    for (const auto &info : engine::listEnginePlaylists(root)) {
                        spelled.emplace_back(info.id, info.path);
                        if (info.titles.size() >= m_playlist.size()
                            && std::equal(m_playlist.begin(), m_playlist.end(), info.titles.begin())) {
                            moving.insert(info.id);
                        }
                    }
                    if (const std::string same = readsAsMoved(spelled, moving, name, movedTo); !same.empty()) {
                        refused.push_back(readsTheSame("Engine DJ", same));
                        plan.write = false;
                    }
                }
                if (plan.write && oldParent != m_parent) {
                    // Engine files a smart playlist by its parent's path,
                    // which a move does not follow (as for a rename).
                    if (const int smart = engine::engineSmartlistsFiledUnder(root, plan.id); smart > 0) {
                        refused.push_back(smartlistsRefusal(smart));
                        plan.write = false;
                    }
                }
            }
        }
        if (!refused.empty()) {
            std::string joined;
            for (const auto &why : refused) {
                ctx.log().record("playlist-tree-move: \"" + name + "\" not moved anywhere: " + why);
                joined += (joined.empty() ? "" : "; ") + why;
            }
            return ChangeOutcome::failure(QStringLiteral("\"%1\" is not moved, nothing was changed: %2. Discard the "
                                                         "staged changes, then stage the move again once that is "
                                                         "done.")
                                              .arg(QString::fromStdString(name), QString::fromStdString(joined)));
        }
        // #361: a moved Pioneer folder's pairing with its "<name> tracks"
        // playlist (its own, and those of the folders inside it) follows
        // to the new Engine path when Engine moves too; where only the
        // Pioneer side moves, it keeps the path Engine has it at, so that
        // the two are still known for one playlist, now in two places
        // (#421); it goes where Engine has that playlist no longer. Where only Engine moves, the pairings of the
        // Engine playlists moved follow it all the same. Read before the
        // first write, so a list Seabass cannot read changes nothing.
        std::optional<TracksChildren> children;
        // By Engine's ids: the playlist moved and every one inside it.
        std::set<std::int64_t> engineSubtree;
        if ((pdbPlan.write && pdbPlan.isFolder) || (oneLibraryPlan.write && oneLibraryPlan.isFolder)
            || (enginePlan.write && !m_pioneerRoot.isEmpty())) {
            children = tracksChildrenOf(ctx, stickRootOfPioneer(m_pioneerRoot));
        }
        if (children && enginePlan.write && !children->pairs.empty()) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, TreeMoveLabel);
            for (const auto &info : infrastructure::engine::listEnginePlaylists(session.writeRoot())) {
                if (info.titles.size() >= m_playlist.size()
                    && std::equal(m_playlist.begin(), m_playlist.end(), info.titles.begin())) {
                    engineSubtree.insert(info.id);
                }
            }
        }
        // #411: the folders moved whose child Seabass cannot tell keep their
        // pairing, with the path here.
        std::map<std::pair<std::string, std::int64_t>, std::string> unclear;
        // #412: the folders that land where Engine has the playlist they are
        // paired with, and that path: they stand for it still, and the
        // pairing goes along. By the id AND the place, or by the path the
        // pairing was made for (a folder put back).
        std::map<std::pair<std::string, std::int64_t>, std::string> landed;
        // #421: the folders moved whose playlist Engine has, elsewhere now,
        // or perhaps has: its playlists cannot be read, or only the id says
        // it (#502: moved and renamed there). Library Health asks about that
        // one, before this move and after it.
        std::set<std::pair<std::string, std::int64_t>> apart;
        std::string oldPath;
        for (const auto &t : m_playlist) {
            oldPath += (oldPath.empty() ? "" : "/") + t;
        }
        std::string newPath;
        for (const auto &t : m_parent) {
            newPath += t + "/";
        }
        newPath += title;
        if (children && !enginePlan.write && hasEngineDatabase(m_enginePath.toStdString())) {
            const std::string stickRoot = stickRootOfPioneer(m_pioneerRoot);
            const std::string engine = m_enginePath.toStdString();
            FormatWriteSession *session = existingFormatWriteSession(ctx, "engine", engine);
            // Read only for a pairing in what moves, and Engine is not written:
            // one that cannot be read does not stop the move, nothing landed.
            std::optional<std::vector<domain::EnginePlaylistInfo>> engineRead;
            bool engineUnreadable = false;
            const auto engineLists = [&]() -> const std::vector<domain::EnginePlaylistInfo> & {
                if (!engineRead) {
                    try {
                        engineRead =
                            infrastructure::engine::listEnginePlaylists(session ? session->writeRoot() : engine);
                    } catch (const std::exception &e) {
                        engineRead.emplace();
                        engineUnreadable = true;
                        ctx.log().record("playlist-tree-move: Engine's playlists cannot be read, the pairing of \"" + name
                                         + "\" stays as it was: " + e.what());
                    }
                }
                return *engineRead;
            };
            // Where a folder moved will be.
            const auto newPathOf = [&](const std::vector<PioneerPlaylistNode> &tree, std::int64_t folderId) {
                for (const auto &[node, path] : spelledPaths(tree)) {
                    if (node.id == folderId) {
                        return newPath + path.substr(oldPath.size());
                    }
                }
                return std::string();
            };
            // Another playlist of the Pioneer side reads as that one.
            const auto hasPath = [](const std::vector<PioneerPlaylistNode> &tree, const std::string &path) {
                const auto all = spelledPaths(tree);
                return std::any_of(all.begin(), all.end(), [&](const auto &one) { return one.second == path; });  // path-ok: beside the id
            };
            const auto land = [&](const char *format, const MovePlan &plan, const std::vector<PioneerPlaylistNode> &tree) {
                for (const auto &pair : children->pairs) {
                    if (pair.format != format || plan.subtree.count(pair.folderId) == 0) {
                        continue;
                    }
                    const auto &lists = engineLists();
                    if (engineUnreadable || std::any_of(lists.begin(), lists.end(), [&](const auto &list) {
                            return list.id == pair.engineId && !list.titles.empty()
                                   && (list.path == pair.enginePath || domain::pairedUnderName(pair.enginePath, list.titles.back())
                                       || !hasPath(tree, list.path));
                        })) {
                        apart.emplace(pair.format, pair.folderId);
                    }
                    const std::string at = newPathOf(tree, pair.folderId);
                    if (at.empty()) {
                        continue;
                    }
                    if (std::any_of(lists.begin(), lists.end(), [&](const auto &list) {
                            return list.path == at && (list.id == pair.engineId || pair.enginePath == at);
                        })) {
                        landed.emplace(std::pair{pair.format, pair.folderId}, at);
                    }
                }
            };
            std::vector<FolderEdit> edits;
            const auto edit = [&](const char *format, const MovePlan &plan, const std::vector<PioneerPlaylistNode> &tree,
                                  std::function<std::vector<std::string>(std::int64_t)> filesOf) {
                std::vector<PioneerPlaylistNode> after = tree;
                for (auto &node : after) {
                    node.parentId = node.id == plan.id ? plan.parentId : node.parentId;
                }
                edits.push_back({format, tree, std::move(after), plan.subtree, std::move(filesOf)});
            };
            if (pdbPlan.write) {
                const auto &rows =
                    sharedPdbRows(ctx, sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, TreeMoveLabel));
                land("rekordbox", pdbPlan, pioneerTreeOf(rows.playlistTree()));
                edit("rekordbox", pdbPlan, pioneerTreeOf(rows.playlistTree()), [&rows, stickRoot](std::int64_t id) {
                    return pdbPlaylistFiles(rows, stickRoot, static_cast<std::uint32_t>(id));
                });
            }
            if (oneLibraryPlan.write) {
                auto &writer = sharedOneLibraryWriter(ctx, pioneer);
                land("onelibrary", oneLibraryPlan, pioneerTreeOf(writer.playlistTree()));
                edit("onelibrary", oneLibraryPlan, pioneerTreeOf(writer.playlistTree()),
                     [&writer, stickRoot](std::int64_t id) { return oneLibraryPlaylistFiles(writer, stickRoot, id); });
            }
            unclear = unclearTracksChildren(ctx, engine, children->pairs, edits);
        }
        // By the Pioneer side's ids: the pairings of the folders moved
        // there. The Engine path is the pair's spelling for a person
        // and for the fit check, so it follows Engine's move.
        const auto moved = [&](const domain::PlaylistTracksChild &p) {
            const MovePlan &plan = p.format == "rekordbox" ? pdbPlan : oneLibraryPlan;
            return (p.format == "rekordbox" || p.format == "onelibrary") && plan.write
                   && plan.subtree.count(p.folderId) > 0;
        };
        // By Engine's ids: the pairings of the Engine playlists moved,
        // whether the Pioneer side moved too or not.
        const auto engineMoved = [&](const domain::PlaylistTracksChild &p) {
            return enginePlan.write && engineSubtree.count(p.engineId) > 0;
        };
        // The old path itself, or one below it: "Mover 2" is not
        // inside "Mover".
        const auto under = [&](const std::string &path) {
            return path.compare(0, oldPath.size(), oldPath) == 0
                   && (path.size() == oldPath.size() || path[oldPath.size()] == '/'); // path-ok: the pairs store keeps enginePath joined
        };
        // Not where only its id would say so (#420).
        std::set<std::pair<std::string, std::int64_t>> stay;
        if (children && enginePlan.write && !children->pairs.empty()) {
            std::vector<std::string> to = m_parent;
            to.push_back(title);
            stay = pairingsThatStay(ctx, pioneer, m_enginePath.toStdString(), children->pairs, EngineTitlesChange{m_playlist, to},
                                    [&](const domain::PlaylistTracksChild &p) {
                                        return engineMoved(p) && !moved(p) && under(p.enginePath)
                                                   ? newPath + p.enginePath.substr(oldPath.size()) : std::string();
                                    });
        }
        if (pdbPlan.write) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, TreeMoveLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            std::optional<uint32_t> before;
            if (pdbPlan.beforeId) {
                before = static_cast<uint32_t>(*pdbPlan.beforeId);
            }
            // Each writer throws for whatever it cannot do; false is only
            // "it is in that place already", and that library is left as
            // it is, said per library in the log below.
            if (rows.movePlaylist(static_cast<uint32_t>(pdbPlan.id), static_cast<uint32_t>(pdbPlan.parentId), before)) {
                rows.endEdit();
                session.noteItemApplied();
                ++done;
            } else {
                leftAlone.push_back("rekordbox has it in that place already");
            }
        }
        if (oneLibraryPlan.write) {
            if (sharedOneLibraryWriter(ctx, pioneer)
                    .movePlaylistUnder(oneLibraryPlan.id, oneLibraryPlan.parentId, oneLibraryPlan.beforeId)) {
                ++done;
            } else {
                leftAlone.push_back("OneLibrary has it in that place already");
            }
        }
        if (enginePlan.write) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, TreeMoveLabel);
            const std::string root = session.writeRoot();
            if (infrastructure::engine::moveEnginePlaylistById(root, enginePlan.id, enginePlan.parentId,
                                                               enginePlan.beforeId)) {
                session.noteItemApplied();
                ++done;
                // A marked folder moved here keeps its mark, with the parent
                // and title the save left on the row.
                refreshEngineFolderMarksAfterTreeEdit(ctx, m_enginePath.toStdString(), root, TreeMoveLabel,
                                                       "moving \"" + name + "\" in Engine", {enginePlan.id});
            } else {
                leftAlone.push_back("Engine DJ has it in that place already");
            }
        }
        if (children) {
            const auto pairsBefore = children->pairs;
            std::erase_if(children->pairs, [&](const domain::PlaylistTracksChild &p) {
                const std::pair at{p.format, p.folderId};
                return !enginePlan.write && moved(p) && !unclear.contains(at) && !landed.contains(at) && !apart.contains(at);
            });
            const bool dropped = children->pairs.size() != pairsBefore.size();
            for (auto &p : children->pairs) {
                if (const auto at = landed.find({p.format, p.folderId}); at != landed.end()) {
                    p.enginePath = at->second;
                } else if (const auto to = unclear.find({p.format, p.folderId}); to != unclear.end()) {
                    p.enginePath = to->second;
                }
            }
            if (enginePlan.write) {
                for (auto &p : children->pairs) {
                    if ((moved(p) || engineMoved(p)) && under(p.enginePath) && !stay.contains({p.format, p.folderId})) {
                        p.enginePath = newPath + p.enginePath.substr(oldPath.size());
                    }
                }
            }
            if (children->pairs != pairsBefore) {
                ctx.log().record("playlist-tree-move: \"" + name + "\" pairing with its Engine playlist "
                                 + (dropped ? "dropped: Engine DJ no longer has it" : "follows it"));
                stageTracksChildren(ctx, stickRootOfPioneer(m_pioneerRoot), std::move(children->pairs));
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("playlist-tree-move: \"" + name + "\" not moved there: " + why);
    }
    if (done == 0 && looked > 0 && lacking == looked) {
        ctx.log().record("playlist-tree-move: \"" + name + "\" is in no library, failed");
        return ChangeOutcome::failure(QStringLiteral("\"%1\" is not moved, nothing was changed: no library on the "
                                                     "stick has it any more, so what was staged after it cannot "
                                                     "follow. Discard the staged changes, then stage them again from "
                                                     "the stick as it is now.")
                                          .arg(QString::fromStdString(name)));
    }
    if (done == 0) {
        ctx.log().record("playlist-tree-move: \"" + name + "\" moved nowhere, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("playlist-tree-move: moved \"" + name + "\" into " + target + " in " + std::to_string(done)
                     + " libraries");
    return ChangeOutcome::success();
}

namespace
{
// #502: what is known of a folder and the Engine playlist it is paired with.
struct ApartBecause
{
    bool sameTitle = true;
    bool sameFolder = true;  // but for their names, in one place
    bool sure = true;        // it is the paired one: only the place differs
    bool tracks = false;     // the folder's playlist has any to compare
    bool browse = true;      // Browse takes the rename that brings them together
    std::vector<std::pair<QString, std::string>> places;  // the Pioneer libraries, and where it is there
};

QString playlistApartText(const std::string &folder, const std::string &engineList, const ApartBecause &is)
{
    const QString engine = productName(domain::product_names::kEngineDj);
    const QString mine = QString::fromStdString(folder);
    const QString theirs = QString::fromStdString(engineList);
    std::set<std::string> names{engineList};
    QStringList libraries;
    // The libraries that have it in one place are said together.
    std::vector<std::pair<QStringList, std::string>> byPlace;
    for (const auto &[library, path] : is.places) {
        names.insert(path);
        libraries << library;
        const auto same = std::find_if(byPlace.begin(), byPlace.end(), [&](const auto &p) { return p.second == path; });
        if (same == byPlace.end()) {
            byPlace.push_back({{library}, path});
        } else {
            same->first << library;
        }
    }
    QString what;
    for (const auto &[at, path] : byPlace) {
        what += (what.isEmpty() ? QStringLiteral("In %1 it is \"%2\"") : QStringLiteral(", in %1 \"%2\""))
                    .arg(at.join(QStringLiteral(" and ")), QString::fromStdString(path));
    }
    what += QStringLiteral(". In %1 the playlist that belonged to it is \"%2\".").arg(engine, theirs);
    const bool two = names.size() == 2;
    const QString which = two ? QStringLiteral("one of the two") : QStringLiteral("them");
    const QString so = two ? QStringLiteral("both") : QStringLiteral("all");
    const QString oneOf =
        is.sameTitle    ? QStringLiteral("move %1 in Browse, so %2 are in the same folder").arg(which, so)
        : !is.browse    ? QStringLiteral("give \"%1\" the name and place of \"%2\" in %3").arg(theirs, mine, engine)
        : is.sameFolder ? QStringLiteral("rename %1 in Browse, so %2 have the same name").arg(which, so)
                        : QStringLiteral("move and rename %1 in Browse, so %2 have the same name in the same folder").arg(which, so);
    const QString then = QStringLiteral(" The tracks stay as they are. Then check the library again: it says what is left to do.");
    if (is.sure) {
        return what + QStringLiteral(" To settle it, %1.").arg(oneOf) + then;
    }
    const QString why = !is.sameTitle ? QStringLiteral("it has another name")
                        : is.tracks   ? QStringLiteral("fewer than half of the tracks are the same")
                                      : QStringLiteral("it has no tracks in %1 that would show it").arg(libraries.join(QStringLiteral(" and ")));
    return what
           + QStringLiteral(" Seabass cannot tell whether it is still the same playlist: %1. If it is, %2. If it is another "
                            "one, make an empty playlist \"%3\" in %4.")
                 .arg(why, oneOf, mine, engine)
           + then;
}
}  // namespace

std::vector<MovedPlaylist> movedPlaylists(const std::vector<domain::PlaylistCatalog> &catalogs, const std::string &pioneerPath,
                                          const std::string &enginePath, const std::vector<domain::UnsureTracksChild> &unsure,
                                          bool *unread, std::vector<PlaylistApart> *apart)
{
    const auto cannotTell = [unread] {
        if (unread != nullptr) {
            *unread = true;
        }
        return std::vector<MovedPlaylist>{};
    };
    using Node = PlaylistPathsRead::Node;
    std::vector<MovedPlaylist> found;
    if (pioneerPath.empty() || !hasEngineDatabase(enginePath)) {
        return found;
    }
    std::string error;
    const auto pairs = infrastructure::local::readPlaylistTracksChildren(
        pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneerPath)), &error);
    if (!pairs) {
        return cannotTell();  // foldPairedTracksChildren() says what is wrong with it
    }
    if (pairs->empty()) {
        return found;
    }
    std::map<std::string, std::vector<Node>> trees;
    for (const auto &catalog : catalogs) {
        const auto read = playlistPathsIn(catalog.format, catalog.format == "engine" ? enginePath : pioneerPath);
        if (!read.error.empty()) {
            return cannotTell();
        }
        trees[catalog.format] = read.nodes;
    }
    const auto there = [](const std::string &file) {
        std::error_code ec;
        return std::filesystem::exists(pathFromUtf8(file), ec);
    };
    // With a library there that was not read, one move cannot make all agree.
    if (!trees.contains("engine") || trees.size() < 2
        || (there(exportPdbOf(pioneerPath)) && !trees.contains("rekordbox"))
        || (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerPath) && !trees.contains("onelibrary"))) {
        return cannotTell();
    }
    const auto treeOf = [&trees](const char *format) {
        const auto tree = trees.find(format);
        return tree == trees.end() ? std::vector<Node>{} : tree->second;
    };
    const auto conflicts = tracksChildConflicts(unsure, {treeOf("engine"), treeOf("rekordbox"), treeOf("onelibrary"), *pairs, {}});
    // A playlist's files in one library, by its id there.
    const auto filesOf = [&catalogs](const std::string &format, const Node &node) {
        std::set<std::string> files;
        for (const auto &catalog : catalogs) {
            if (catalog.format != format) {
                continue;
            }
            for (const auto &track : catalog.tracks) {
                for (const auto &m : track.playlists) {
                    if (m.name == node.path && static_cast<std::int64_t>(m.playlistId) == node.id) {  // path-ok: beside the id
                        files.insert(application::normalizedPathKey(track.filePath));
                    }
                }
            }
        }
        return files;
    };
    const auto nodeOf = [&trees](const std::string &format, std::int64_t id) -> const Node * {
        const auto &nodes = trees.at(format);
        const auto at = std::find_if(nodes.begin(), nodes.end(), [id](const Node &n) { return n.id == id; });
        return at == nodes.end() ? nullptr : &*at;
    };
    std::set<std::int64_t> asked;
    for (const auto &first : *pairs) {
        const Node *engine = asked.insert(first.engineId).second ? nodeOf("engine", first.engineId) : nullptr;
        if (!engine || engine->titles.empty()) {
            continue;
        }
        std::map<std::string, const Node *> nodes{{"engine", engine}};
        MovedPlaylist moved;
        bool plain = true;
        for (const auto &pair : *pairs) {
            if (pair.engineId != first.engineId || !trees.contains(pair.format)) {
                continue;
            }
            const Node *folder = nodeOf(pair.format, pair.folderId);
            const Node *child = nodeOf(pair.format, pair.childId);
            if (!folder || !folder->folder || !child || child->folder || folder->titles.empty()
                || child->titles.size() != folder->titles.size() + 1
                || !std::equal(folder->titles.begin(), folder->titles.end(), child->titles.begin())) {
                continue;  // stale
            }
            const auto files = filesOf(pair.format, *folder);
            // Under another name it is that child only where the scan
            // folded it, or could not tell.
            const bool named = child->titles.back() == domain::playlistTracksChildName(folder->titles.back());
            const bool told = named || !files.empty();
            // The id alone may be another playlist's, of a new library.
            bool paired = engine->path == pair.enginePath;
            if (!paired && domain::pairedUnderName(pair.enginePath, engine->titles.back())) {
                const auto theirs = filesOf("engine", *engine);
                const auto shared = std::count_if(files.begin(), files.end(), [&](const auto &f) { return theirs.contains(f); });
                paired = !files.empty() && static_cast<std::size_t>(shared) * 2 >= files.size();
            }
            plain = plain && told && paired && nodes.emplace(pair.format, folder).second;
            moved.pairs.push_back(pair);
        }
        const std::string &title = engine->titles.back();
        std::set<std::vector<std::string>> places;
        for (const auto &[format, node] : nodes) {
            plain = plain && node->titles.back() == title;
            places.insert(node->titles);
        }
        if (!plain || nodes.size() != trees.size() || places.size() < 2) {
            continue;
        }
        for (const auto &[format, node] : nodes) {
            moved.places[format] = node->titles;
            moved.ids[format] = node->id;
            moved.paths.insert(node->path);
            for (const Node &n : trees.at(format)) {
                if (n.titles.size() > node->titles.size()
                    && std::equal(node->titles.begin(), node->titles.end(), n.titles.begin())) {
                    moved.inside.insert(n.path);
                }
            }
            moved.tracksDiffer = moved.tracksDiffer || filesOf(format, *node) != filesOf("engine", *engine);
        }
        for (const auto &place : places) {
            const std::vector<std::string> into(place.begin(), place.end() - 1);
            for (const auto &[format, node] : nodes) {
                // One playlist or folder reads as the place, its own if it
                // is there and none if not.
                const auto reading = std::count_if(trees.at(format).begin(), trees.at(format).end(), [&](const Node &n) {
                    return n.path == joinedTitles(place);  // path-ok: another one that reads the same is in the way
                });
                plain = plain && reading == (node->titles == place ? 1 : 0);
                // Never into itself.
                plain = plain && (place == node->titles || place.size() <= node->titles.size()
                                  || !std::equal(node->titles.begin(), node->titles.end(), place.begin()));
                std::vector<std::string> above;
                for (const auto &folderTitle : into) {
                    above.push_back(folderTitle);
                    const auto at = std::find_if(trees.at(format).begin(), trees.at(format).end(),
                                                 [&](const Node &n) { return n.titles == above; });
                    // A playlist there takes nothing in; Engine has no
                    // folders, one with tracks is a playlist.
                    plain = plain && (at == trees.at(format).end()
                                      || (format == "engine" ? filesOf(format, *at).empty() || node->titles == place : at->folder));
                    if (above == into && at != trees.at(format).end()) {
                        moved.folderThere[place].insert(format);
                    }
                }
            }
        }
        for (const TracksChildConflict &conflict : conflicts) {
            plain = plain && std::none_of(moved.paths.begin(), moved.paths.end(), [&](const auto &path) {
                return conflict.covers.contains(path) || conflict.holds.contains(path);
            });
        }
        if (plain) {
            found.push_back(std::move(moved));
        }
    }
    // One inside another of these goes along with it.
    const auto insideOf = [](const MovedPlaylist &inner, const MovedPlaylist &outer) {
        return std::all_of(inner.places.begin(), inner.places.end(), [&](const auto &place) {
            const auto &above = outer.places.at(place.first);
            return place.second.size() > above.size() && std::equal(above.begin(), above.end(), place.second.begin());
        });
    };
    std::vector<MovedPlaylist> outermost;
    for (const MovedPlaylist &playlist : found) {
        if (std::none_of(found.begin(), found.end(), [&](const auto &other) { return insideOf(playlist, other); })) {
            outermost.push_back(playlist);
        }
    }
    if (apart == nullptr) {
        return outermost;
    }
    // #502: the pairs that are apart and none of those.
    const auto has = [&trees](const std::string &format, const std::string &path) {
        const auto tree = trees.find(format);
        return tree != trees.end() && std::any_of(tree->second.begin(), tree->second.end(), [&](const Node &n) {
                   return n.path == path;  // path-ok: anything that reads as the place is there
               });
    };
    const auto addInside = [](std::set<std::string> &inside, const std::vector<Node> &nodes, const Node &outer) {
        for (const Node &n : nodes) {
            if (n.titles.size() > outer.titles.size() && std::equal(outer.titles.begin(), outer.titles.end(), n.titles.begin())) {
                inside.insert(n.path);
            }
        }
    };
    const PairedPlaylists stick{treeOf("engine"), treeOf("rekordbox"), treeOf("onelibrary"), *pairs, {}};
    std::vector<PlaylistApart> questions;
    asked.clear();
    for (const auto &first : *pairs) {
        const Node *engine = asked.insert(first.engineId).second ? nodeOf("engine", first.engineId) : nullptr;
        if (!engine || engine->titles.empty()
            || std::any_of(found.begin(), found.end(), [&](const auto &m) { return m.ids.at("engine") == engine->id; })) {
            continue;
        }
        PlaylistApart question;
        ApartBecause is;
        std::map<std::string, std::string> places;  // by format
        // Another playlist of the Pioneer side reads as Engine's place.
        const auto anotherThere = [&](const std::string &format) {
            const auto tree = trees.find(format);
            return tree != trees.end() && std::any_of(tree->second.begin(), tree->second.end(), [&](const Node &n) {
                       const auto *pair = n.folder ? domain::pairedChildOf(*pairs, format, n.id) : nullptr;
                       return n.path == engine->path && (!pair || pair->engineId != engine->id);  // path-ok: beside the id
                   });
        };
        const bool another = anotherThere("rekordbox") || anotherThere("onelibrary");
        for (const auto &pair : *pairs) {
            if (pair.engineId != first.engineId || !trees.contains(pair.format)) {
                continue;
            }
            const Node *folder = nodeOf(pair.format, pair.folderId);
            const Node *child = nodeOf(pair.format, pair.childId);
            if (!folder || !folder->folder || !child || child->folder || folder->titles.empty()
                || child->titles.size() != folder->titles.size() + 1
                || !std::equal(folder->titles.begin(), folder->titles.end(), child->titles.begin())) {
                continue;  // stale
            }
            places.emplace(pair.format, folder->path);
            // One name whose accents are stored in two ways has its own row
            // (accentConflicts()), and so has a renamed child's (#411).
            if (folder->path == engine->path || sameButForAccents(folder->path, engine->path) || has("engine", folder->path)
                || std::any_of(conflicts.begin(), conflicts.end(), [&](const TracksChildConflict &c) {
                       return c.covers.contains(folder->path) || c.holds.contains(folder->path)
                              || c.covers.contains(engine->path) || c.holds.contains(engine->path);
                   })) {
                continue;
            }
            const auto files = filesOf(pair.format, *folder);
            const auto theirs = filesOf("engine", *engine);
            const auto shared = std::count_if(files.begin(), files.end(), [&](const auto &f) { return theirs.contains(f); });
            const bool half = !files.empty() && static_cast<std::size_t>(shared) * 2 >= files.size();
            const bool inPlace = engine->path == pair.enginePath;
            const bool named = inPlace || domain::pairedUnderName(pair.enginePath, engine->titles.back());
            // Only the id says so, which a new Engine library gives to
            // another playlist: the one the Pioneer side has there too.
            if (!half && !named && another) {
                continue;
            }
            if (question.name.empty()) {
                question.name = folder->path;
                question.engineList = engine->path;
            }
            const bool sameTitle = folder->titles.back() == engine->titles.back();
            is.sameTitle = is.sameTitle && sameTitle;
            is.sameFolder = is.sameFolder && folder->titles.size() == engine->titles.size()
                && std::equal(folder->titles.begin(), folder->titles.end() - 1, engine->titles.begin());
            is.sure = is.sure && (inPlace || (half && sameTitle));
            is.tracks = is.tracks || !files.empty();
            is.browse = is.browse && joinsFolder(stick, folder->path, engine->path);
            question.paths.insert(folder->path);
            // Perhaps not the paired one: its own row stays, held.
            (half || (named && !another) ? question.paths : question.inside).insert(engine->path);
        }
        if (question.name.empty()) {
            continue;
        }
        if (question.paths.contains(engine->path)) {
            question.inside.erase(engine->path);
        }
        // In every library, also one not paired or that agrees with Engine:
        // what is inside would bring the place along into the others.
        for (const auto &[format, nodes] : trees) {
            for (const Node &n : nodes) {
                if (question.paths.contains(n.path) || n.path == engine->path) {  // path-ok: spelled paths compared
                    addInside(question.inside, nodes, n);
                }
            }
        }
        for (const char *format : {"rekordbox", "onelibrary"}) {
            if (const auto at = places.find(format); at != places.end()) {
                is.places.push_back({pioneerLibraryName(format), at->second});
            } else if (has(format, question.name)) {
                is.places.push_back({pioneerLibraryName(format), question.name});
            }
        }
        question.text = playlistApartText(question.name, engine->path, is);
        questions.push_back(std::move(question));
    }
    // What is inside another that waits, waits with it.
    const auto waits = [&questions](const std::set<std::string> &paths) {
        return std::any_of(questions.begin(), questions.end(), [&](const PlaylistApart &q) {
            return std::all_of(paths.begin(), paths.end(), [&](const auto &path) { return q.inside.contains(path); });
        });
    };
    std::erase_if(outermost, [&](const MovedPlaylist &playlist) { return waits(playlist.paths); });
    for (const PlaylistApart &question : questions) {
        const bool inMoved = std::any_of(outermost.begin(), outermost.end(), [&](const MovedPlaylist &m) {
            return std::all_of(question.paths.begin(), question.paths.end(), [&](const auto &path) { return m.inside.contains(path); });
        });
        if (!inMoved && !waits(question.paths)) {
            apart->push_back(question);
        }
    }
    return outermost;
}

SettleMovedPlaylistChange::SettleMovedPlaylistChange(QString pioneerRoot, QString enginePath, MovedPlaylist playlist,
                                                     std::string reference)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_reference(std::move(reference))
{
    Q_ASSERT(m_playlist.places.contains(m_reference));
}

QString SettleMovedPlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("playlist-settle-move:") + QString::fromStdString(playlist);
}

std::string SettleMovedPlaylistChange::nameOf(const MovedPlaylist &playlist)
{
    return joinedTitles(playlist.places.at("engine"));
}

QString SettleMovedPlaylistChange::id() const
{
    return idFor(nameOf(m_playlist));
}

QString SettleMovedPlaylistChange::owner() const
{
    return QStringLiteral("library-health");
}

QStringList SettleMovedPlaylistChange::libraries() const
{
    QStringList names;
    for (const auto &[format, titles] : m_playlist.places) {
        if (titles != target()) {
            names << QString::fromStdString(format);
        }
    }
    return names;
}

QString SettleMovedPlaylistChange::description() const
{
    const std::vector<std::string> into(target().begin(), target().end() - 1);
    return QStringLiteral("Move \"%1\" to %2")
        .arg(QString::fromStdString(target().back()),
             into.empty() ? QStringLiteral("the top level")
                          : QStringLiteral("the folder \"%1\"").arg(QString::fromStdString(spokenTitles(into))));
}

QString SettleMovedPlaylistChange::subject() const
{
    return QString::fromStdString(target().back());
}

QString SettleMovedPlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString SettleMovedPlaylistChange::verb() const
{
    return QStringLiteral("moved");
}

QStringList SettleMovedPlaylistChange::formatsTouched() const
{
    return touched(libraries());
}

std::vector<BackupTarget> SettleMovedPlaylistChange::filesToBackup(SaveContext &) const
{
    auto targets = backupsFor(libraries(), m_pioneerRoot, m_enginePath, TreeMoveLabel, /*writesMarks=*/true);
    targets.push_back(tracksChildrenBackup(m_pioneerRoot, TreeMoveLabel));
    return targets;
}

QStringList SettleMovedPlaylistChange::playlistNamesReliedOn() const
{
    QStringList names;
    for (const auto &[format, titles] : m_playlist.places) {
        for (std::size_t n = 1; n <= titles.size(); ++n) {
            const auto name = QString::fromStdString(
                joinedTitles({titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(n)}));
            if (!names.contains(name)) {
                names << name;
            }
        }
    }
    return names;
}

QStringList SettleMovedPlaylistChange::playlistNamesMade() const
{
    return {QString::fromStdString(joinedTitles(target()))};
}

ChangeOutcome SettleMovedPlaylistChange::apply(SaveContext &ctx)
{
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    const std::string title = target().back();
    const std::vector<std::string> into(target().begin(), target().end() - 1);
    const QString place = into.empty() ? QStringLiteral("the top level")
                                       : QStringLiteral("the folder \"%1\"").arg(QString::fromStdString(spokenTitles(into)));
    const auto nameOfLibrary = [](const std::string &format) {
        return format == "engine" ? productName(domain::product_names::kEngineDj) : pioneerLibraryName(format);
    };
    // Every library, as the save has it by now.
    struct Now
    {
        std::vector<std::vector<std::string>> titles;
        std::vector<std::int64_t> ids;  // one for each of `titles`
        std::set<std::vector<std::string>> folders;
    };
    const auto readNow = [&](const std::string &format) {
        Now now;
        const auto take = [&now](const std::vector<PioneerPlaylistNode> &tree) {
            for (const auto &[node, titles] : titleChains(tree)) {
                now.titles.push_back(titles);
                now.ids.push_back(node.id);
                if (node.isFolder) {
                    now.folders.insert(titles);
                }
            }
        };
        // What the reference has is only read.
        const bool writes = libraries().contains(QString::fromStdString(format));
        if (format == "rekordbox") {
            if (writes || existingFormatWriteSession(ctx, "rekordbox", pioneer)) {
                take(pioneerTreeOf(
                    sharedPdbRows(ctx, sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, TreeMoveLabel)).playlistTree()));
            } else {
                take(pioneerTreeOf(infrastructure::rekordbox::PdbRowWriter(exportPdbOf(pioneer)).playlistTree()));
            }
        } else if (format == "onelibrary") {
            if (writes) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), TreeMoveLabel);
            }
            if (writes || existingOneLibraryWriter(ctx, pioneer)) {
                take(pioneerTreeOf(sharedOneLibraryWriter(ctx, pioneer).playlistTree()));
            } else {
                take(pioneerTreeOf(infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer)));
            }
        } else {
            FormatWriteSession *session = writes ? &sharedFormatWriteSession(ctx, "engine", engine, 1, TreeMoveLabel)
                                                 : existingFormatWriteSession(ctx, "engine", engine);
            const std::string root = session ? session->writeRoot() : engine;
            for (const auto &list : infrastructure::engine::listEnginePlaylists(root)) {
                now.titles.push_back(list.titles);
                now.ids.push_back(list.id);
                if (infrastructure::engine::engineTrackIdsInPlaylistById(root, list.id).empty()) {
                    now.folders.insert(list.titles);
                }
            }
        }
        return now;
    };
    const auto leaveAlone = [&](const QString &why) {
        const QString said = QStringLiteral("\"%1\" was not moved, nothing was changed for it: %2. Check the library again "
                                            "to see where it is now.")
                                 .arg(QString::fromStdString(title), why);
        ctx.log().record("playlist-settle-move: " + said.toStdString());
        ctx.addSummaryNote(said);
        return ChangeOutcome::leaveAlone();
    };
    try {
        std::vector<std::string> lackFolder;
        for (const auto &[format, titles] : m_playlist.places) {
            const Now now = readNow(format);
            const QString library = nameOfLibrary(format);
            const auto count = [&now](const std::vector<std::string> &wanted) {
                return std::count(now.titles.begin(), now.titles.end(), wanted);
            };
            if (count(titles) != 1) {
                return leaveAlone(QStringLiteral("in %1 it is not where it was when the library was checked").arg(library));
            }
            const auto at = std::find(now.titles.begin(), now.titles.end(), titles) - now.titles.begin();
            if (now.ids.at(static_cast<std::size_t>(at)) != m_playlist.ids.at(format)) {
                return leaveAlone(QStringLiteral("in %1 another playlist has its name and place by now").arg(library));
            }
            if (titles == target()) {
                continue;
            }
            if (std::any_of(now.titles.begin(), now.titles.end(),
                            [&](const auto &other) { return joinedTitles(other) == joinedTitles(target()); })) {
                return leaveAlone(QStringLiteral("%1 has another \"%2\" in %3 by now")
                                      .arg(library, QString::fromStdString(title), place));
            }
            // What is in it would read as another one there does, a title
            // holding a "/": the move itself would refuse it, and with it
            // the whole save.
            std::vector<std::pair<std::int64_t, std::string>> spelled;
            std::set<std::int64_t> moving;
            for (std::size_t i = 0; i < now.titles.size(); ++i) {
                spelled.emplace_back(now.ids[i], joinedTitles(now.titles[i]));
                if (now.titles[i].size() >= titles.size() && std::equal(titles.begin(), titles.end(), now.titles[i].begin())) {
                    moving.insert(now.ids[i]);
                }
            }
            if (const std::string same = readsAsMoved(spelled, moving, joinedTitles(titles), joinedTitles(target())); !same.empty()) {
                return leaveAlone(QStringLiteral("%1 has another playlist or folder that reads \"%2\", as one inside it would "
                                                 "there. Rename one of the two first")
                                      .arg(library, QString::fromStdString(same)));
            }
            for (std::size_t n = 1; n <= into.size(); ++n) {
                const std::vector<std::string> above(into.begin(), into.begin() + static_cast<std::ptrdiff_t>(n));
                if (count(above) > 1 || (count(above) == 1 && !now.folders.contains(above))) {
                    return leaveAlone(QStringLiteral("%1 has a playlist, or two folders, named \"%2\" by now, so "
                                                     "nothing can go into it")
                                          .arg(library, QString::fromStdString(spokenTitles(above))));
                }
            }
            if (!into.empty() && count(into) == 0) {
                const auto there = m_playlist.folderThere.find(target());
                if (there != m_playlist.folderThere.end() && there->second.contains(format)) {
                    return leaveAlone(QStringLiteral("%1 has no folder \"%2\" any more, it was renamed or deleted")
                                          .arg(library, QString::fromStdString(spokenTitles(into))));
                }
                lackFolder.push_back(format);
            }
            if (format == "engine") {
                const std::string root = sharedFormatWriteSession(ctx, "engine", engine, 1, TreeMoveLabel).writeRoot();
                const auto ids = infrastructure::engine::enginePlaylistIdsByTitles(root, titles);
                if (ids.size() == 1 && infrastructure::engine::engineSmartlistsFiledUnder(root, ids.front()) > 0) {
                    return leaveAlone(QStringLiteral("%1 files a smart playlist under it, which would lose its place. Move "
                                                     "that one elsewhere in %1 first")
                                          .arg(library));
                }
            }
        }
        for (const std::string &format : lackFolder) {
            if (format == "rekordbox") {
                FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, TreeMoveLabel);
                auto &rows = sharedPdbRows(ctx, session);
                (void)pdbMakeFolders(rows, target());
                rows.endEdit();
                session.noteItemApplied();
            } else if (format == "onelibrary") {
                (void)oneLibraryMakeFolders(sharedOneLibraryWriter(ctx, pioneer), target());
            } else {
                FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", engine, 1, TreeMoveLabel);
                (void)createEnginePlaylistMarkingFolders(ctx, engine, session.writeRoot(), into, false, /*folderLast=*/true,
                                                         TreeMoveLabel);
                session.noteItemApplied();
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    // Together what is at one place; Engine last or with them, so that every
    // pairing ends with the path Engine has it at.
    std::map<std::vector<std::string>, QStringList> from;
    for (const QString &library : libraries()) {
        from[m_playlist.places.at(library.toStdString())] << library;
    }
    std::vector<std::pair<std::vector<std::string>, QStringList>> moves(from.begin(), from.end());
    std::stable_partition(moves.begin(), moves.end(),
                          [](const auto &move) { return !move.second.contains(QStringLiteral("engine")); });
    for (const auto &[titles, there] : moves) {
        const ChangeOutcome moved =
            MovePlaylistChange(m_pioneerRoot, m_enginePath, titles, into, std::string(), there).apply(ctx);
        if (!moved.ok || moved.skipped) {
            return moved.ok ? ChangeOutcome::failure(QStringLiteral("\"%1\" could not be moved.").arg(QString::fromStdString(title)))
                            : moved;
        }
    }
    // A library already at the place was not moved, so its pairing still
    // names the path Engine had the playlist at, and so do those of the
    // folders in it.
    try {
        auto pairs = tracksChildrenOf(ctx, stickRootOfPioneer(m_pioneerRoot)).pairs;
        const auto before = pairs;
        const std::string now = joinedTitles(target());
        for (const auto &was : m_playlist.pairs) {
            for (auto &pair : pairs) {
                if (pair.format != was.format) {
                    continue;
                }
                if (pair.folderId == was.folderId && pair.childId == was.childId && pair.engineId == was.engineId) {
                    pair.enginePath = now;
                } else if (pair.enginePath.starts_with(was.enginePath + "/") && was.enginePath != now) { // path-ok: the pairs store keeps enginePath joined
                    pair.enginePath = now + pair.enginePath.substr(was.enginePath.size());
                }
            }
        }
        if (pairs != before) {
            stageTracksChildren(ctx, stickRootOfPioneer(m_pioneerRoot), std::move(pairs));
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    return ChangeOutcome::success();
}

namespace
{

constexpr const char *OrderLabel = "playlist-order";

// One library's children of the folder a reorder names, read before any
// library is written.
struct LevelPlan
{
    // The folder is there, and its children were read.
    bool read = false;
    std::int64_t parentId = 0;
    // The children in the library's own order, and their titles.
    std::vector<std::int64_t> ids;
    std::vector<std::string> titles;
    // Why this library keeps its own order: a note for the summary, with
    // OthersSaid where it says which libraries have the order, known only
    // once every library was tried.
    QString leftAlone;
};

// Stands in a LevelPlan::leftAlone note for the sentence naming the
// libraries that have the new order ("Nothing was changed in any
// library." when none has it).
const QString OthersSaid = QStringLiteral("{others}");

// The first title `titles` holds twice, or none.
std::optional<std::string> twiceIn(const std::vector<std::string> &titles)
{
    std::set<std::string> seen;
    for (const auto &t : titles) {
        if (!seen.insert(t).second) {
            return t;
        }
    }
    return std::nullopt;
}

}  // namespace

ReorderPlaylistsChange::ReorderPlaylistsChange(QString pioneerRoot, QString enginePath, std::vector<std::string> folder,
                                               std::vector<std::string> order, std::string dragged, QString shown,
                                               QStringList libraries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_folder(std::move(folder)),
      m_order(std::move(order)), m_dragged(std::move(dragged)), m_shown(std::move(shown)),
      m_libraries(std::move(libraries))
{
}

QString ReorderPlaylistsChange::idFor(const std::vector<std::string> &folder)
{
    QStringList titles;
    for (const auto &t : folder) {
        titles << QString::fromStdString(t);
    }
    return QStringLiteral("addcue:order-playlists:") + titles.join(PlaylistFileSeparator);
}

QString ReorderPlaylistsChange::id() const
{
    return idFor(m_folder);
}

QString ReorderPlaylistsChange::owner() const
{
    return QStringLiteral("addcue");
}

QString ReorderPlaylistsChange::description() const
{
    if (m_folder.empty()) {
        return QStringLiteral("Put the top level's playlists in the order shown");
    }
    return QStringLiteral("Put the playlists in \"%1\" in the order shown")
        .arg(QString::fromStdString(spokenTitles(m_folder)));
}

QString ReorderPlaylistsChange::subject() const
{
    return QString::fromStdString(spokenTitles(m_folder));
}

QString ReorderPlaylistsChange::playlistEdited() const
{
    return QString::fromStdString(spokenTitles(m_folder));
}

QString ReorderPlaylistsChange::unit() const
{
    return QStringLiteral("folders");
}

QString ReorderPlaylistsChange::verb() const
{
    return QStringLiteral("reordered");
}

QStringList ReorderPlaylistsChange::formatsTouched() const
{
    return touched(m_libraries);
}

QStringList ReorderPlaylistsChange::playlistNamesReliedOn() const
{
    QStringList parts;
    for (const auto &t : m_folder) {
        parts << QString::fromStdString(t);
    }
    const QString folder = parts.join(QLatin1Char('/'));
    const QString prefix = folder.isEmpty() ? QString() : folder + QLatin1Char('/');
    QStringList names;
    if (!folder.isEmpty()) {
        names << folder;
    }
    for (const auto &child : m_order) {
        names << prefix + QString::fromStdString(child);
    }
    return names;
}

std::vector<BackupTarget> ReorderPlaylistsChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, OrderLabel, /*writesMarks=*/false);
}

ChangeOutcome ReorderPlaylistsChange::apply(SaveContext &ctx)
{
    const std::string name = spokenTitles(m_folder);
    const QString folderSpoken = m_folder.empty() ? QStringLiteral("the top level of the playlist list")
                                                  : QStringLiteral("\"%1\"").arg(QString::fromStdString(name));
    const QString FolderSpoken = m_folder.empty() ? QStringLiteral("The top level of the playlist list") : folderSpoken;
    const std::string pioneer = m_pioneerRoot.toStdString();
    // Two of one title in the order shown: which is which cannot be told
    // in the other libraries, so none is written.
    if (const auto twice = twiceIn(m_order)) {
        ctx.log().record("playlist-order: " + name + " left as it is everywhere: the order shown holds \"" + *twice
                         + "\" twice");
        ctx.addSummaryNote(QStringLiteral("The new order of %1 is not saved in any library: two playlists there are "
                                          "called \"%2\", and Seabass cannot tell them apart. Rename one of them, "
                                          "then drag again.")
                               .arg(folderSpoken, QString::fromStdString(*twice)));
        // Still to do once renamed: left alone, said by the note.
        return ChangeOutcome::leaveAlone();
    }
    // A rekordbox or OneLibrary tree: the folder by its titles, its
    // children in the library's own order.
    const auto planTree = [&](const QString &library, const auto &tree) {
        LevelPlan plan;
        if (!m_folder.empty()) {
            const auto folders = playlistNodesByTitles(tree, m_folder);
            if (folders.empty()) {
                plan.leftAlone = QStringLiteral("%1 keeps its own order of %2: it has no such folder, so nothing "
                                                "needs doing there. %3")
                                     .arg(library, folderSpoken, OthersSaid);
                return plan;
            }
            if (folders.size() > 1) {
                plan.leftAlone = QStringLiteral("%1 keeps its own order of %2: it has %3 folders of that name. "
                                                "Rename all but one of them in %1, then drag again.")
                                     .arg(library, folderSpoken)
                                     .arg(folders.size());
                return plan;
            }
            if (!folders.front().isFolder) {
                plan.leftAlone = QStringLiteral("%1 keeps its own order of %2: there it is a playlist, not a "
                                                "folder, so it holds no playlists to order; nothing needs doing.")
                                     .arg(library, folderSpoken);
                return plan;
            }
            plan.parentId = static_cast<std::int64_t>(folders.front().id);
        }
        using Node = typename std::decay_t<decltype(tree)>::value_type;
        std::vector<Node> children;
        for (const auto &n : tree) {
            if (static_cast<std::int64_t>(n.parentId) == plan.parentId) {
                children.push_back(n);
            }
        }
        // Each writer's own order: by sort_order or sequenceNo, ties in
        // the order the tree lists them.
        std::stable_sort(children.begin(), children.end(), [](const Node &a, const Node &b) {
            if constexpr (requires { a.sortOrder; }) {
                return a.sortOrder < b.sortOrder;
            } else {
                return a.sequenceNo < b.sequenceNo;
            }
        });
        for (const auto &n : children) {
            plan.ids.push_back(static_cast<std::int64_t>(n.id));
            plan.titles.push_back(n.name);
        }
        plan.read = true;
        return plan;
    };
    LevelPlan pdbPlan;
    LevelPlan oneLibraryPlan;
    LevelPlan enginePlan;
    const bool pdbAsked = m_libraries.contains(QStringLiteral("rekordbox"));
    const bool oneLibraryAsked = m_libraries.contains(QStringLiteral("onelibrary"));
    const bool engineAsked = m_libraries.contains(QStringLiteral("engine"));
    int done = 0;
    try {
        if (pdbAsked) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, OrderLabel);
            pdbPlan = planTree(QStringLiteral("rekordbox"), sharedPdbRows(ctx, session).playlistTree());
        }
        if (oneLibraryAsked) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), OrderLabel);
            oneLibraryPlan = planTree(QStringLiteral("OneLibrary"), sharedOneLibraryWriter(ctx, pioneer).playlistTree());
        }
        if (engineAsked) {
            namespace engine = infrastructure::engine;
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, OrderLabel);
            const std::string root = session.writeRoot();
            const QString engineDj = QStringLiteral("Engine DJ");
            // Damaged links, anywhere in m.db: Engine is left alone, said
            // in the summary; the other libraries are still written.
            const QString damaged =
                QStringLiteral("%1 keeps its own order in Engine DJ: Seabass found damaged playlist links in Engine "
                               "DJ's library and does not change it then. %2 Export the library to the stick again "
                               "from Engine DJ to repair it, then drag here again.")
                    .arg(FolderSpoken, OthersSaid);
            try {
                bool found = true;
                if (!m_folder.empty()) {
                    const auto ids = engine::enginePlaylistIdsByTitles(root, m_folder);
                    if (ids.empty()) {
                        enginePlan.leftAlone = QStringLiteral("%1 keeps its own order of %2: it has no such folder, "
                                                              "so nothing needs doing there. %3")
                                                   .arg(engineDj, folderSpoken, OthersSaid);
                        found = false;
                    } else if (ids.size() > 1) {
                        enginePlan.leftAlone = QStringLiteral("%1 keeps its own order of %2: it has %3 folders of "
                                                              "that name. Rename all but one of them in %1, then drag "
                                                              "again.")
                                                   .arg(engineDj, folderSpoken)
                                                   .arg(ids.size());
                        found = false;
                    } else {
                        enginePlan.parentId = ids.front();
                    }
                }
                if (found) {
                    if (const auto children = engine::engineChildrenInOrder(root, enginePlan.parentId)) {
                        if (children->empty()) {
                            // Engine DJ marks no folder: a node holding no
                            // playlists is a playlist there, or an empty one.
                            enginePlan.leftAlone = QStringLiteral("%1 keeps its own order of %2: there it holds no "
                                                                  "playlists, so there is nothing to put in order. %3")
                                                       .arg(engineDj, folderSpoken, OthersSaid);
                        } else {
                            for (const auto &child : *children) {
                                enginePlan.ids.push_back(child.id);
                                enginePlan.titles.push_back(child.title);
                            }
                            enginePlan.read = true;
                        }
                    } else {
                        ctx.log().record("playlist-order: " + name + " in Engine DJ: its links do not form one chain");
                        enginePlan.leftAlone = damaged;
                    }
                }
            } catch (const std::exception &e) {
                ctx.log().record("playlist-order: " + name + " left alone in Engine DJ: " + e.what());
                enginePlan = LevelPlan{};
                enginePlan.leftAlone = damaged;
            }
        }
        // Two children of one title in any library: no library is
        // written, so no two are left in different orders by a guess.
        for (const auto &[library, plan] : {std::pair<const char *, const LevelPlan *>{"rekordbox", &pdbPlan},
                                            {"OneLibrary", &oneLibraryPlan},
                                            {"Engine DJ", &enginePlan}}) {
            if (const auto twice = plan->read ? twiceIn(plan->titles) : std::nullopt) {
                ctx.log().record("playlist-order: " + name + " left as it is everywhere: " + library + " has two \""
                                 + *twice + "\" there");
                ctx.addSummaryNote(QStringLiteral("The new order of %1 is not saved in any library: %2 has two "
                                                  "playlists called \"%3\" there, and Seabass cannot tell them "
                                                  "apart. Rename one of them, then drag again.")
                                       .arg(folderSpoken, QString::fromLatin1(library), QString::fromStdString(*twice)));
                return ChangeOutcome::leaveAlone();
            }
        }
        // The new order of one library's children, by its ids.
        const auto newOrder = [&](const LevelPlan &plan) {
            std::vector<std::int64_t> ids;
            for (const std::size_t i : domain::orderFollowing(m_order, plan.titles)) {
                ids.push_back(plan.ids[i]);
            }
            return ids;
        };
        if (pdbPlan.read) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, OrderLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            std::vector<uint32_t> ids;
            for (const std::int64_t id : newOrder(pdbPlan)) {
                ids.push_back(static_cast<uint32_t>(id));
            }
            if (rows.reorderPlaylistLevel(static_cast<uint32_t>(pdbPlan.parentId), ids)) {
                rows.endEdit();
                session.noteItemApplied();
                ++done;
            } else {
                ctx.log().record("playlist-order: " + name + " in rekordbox is in that order already");
            }
        }
        if (oneLibraryPlan.read) {
            if (sharedOneLibraryWriter(ctx, pioneer).reorderPlaylistLevel(oneLibraryPlan.parentId, newOrder(oneLibraryPlan))) {
                ++done;
            } else {
                ctx.log().record("playlist-order: " + name + " in OneLibrary is in that order already");
            }
        }
        if (enginePlan.read) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, OrderLabel);
            if (infrastructure::engine::reorderEnginePlaylistSiblings(session.writeRoot(), enginePlan.parentId,
                                                                      newOrder(enginePlan))) {
                session.noteItemApplied();
                ++done;
            } else {
                ctx.log().record("playlist-order: " + name + " in Engine DJ is in that order already");
            }
        }
    } catch (const std::exception &e) {
        ctx.log().record("playlist-order: " + name + " failed: " + e.what());
        // The raw reason is for the log; the person reads what, why, next.
        return ChangeOutcome::failure(QStringLiteral("The new order of %1 is not saved, and nothing was changed: a "
                                                     "library on the stick did not take it as written (the save log "
                                                     "has the details). Save again; if it fails once more, discard "
                                                     "the staged changes, then drag again.")
                                          .arg(folderSpoken));
    }
    // Which libraries have the new order now: each one read, written or
    // in that order already. Said in the notes only now, so no note says
    // another library has it when none does.
    QStringList have;
    for (const auto &[library, plan] : {std::pair<QString, const LevelPlan *>{QStringLiteral("rekordbox"), &pdbPlan},
                                        {QStringLiteral("OneLibrary"), &oneLibraryPlan},
                                        {QStringLiteral("Engine DJ"), &enginePlan}}) {
        if (plan->read) {
            have << library;
        }
    }
    QString others = QStringLiteral("Nothing was changed in any library.");
    if (have.size() == 1) {
        others = QStringLiteral("%1 has the new order.").arg(have.front());
    } else if (have.size() > 1) {
        const QString last = have.takeLast();
        others = QStringLiteral("%1 and %2 have the new order.").arg(have.join(QStringLiteral(", ")), last);
    }
    for (const LevelPlan *plan : {&pdbPlan, &oneLibraryPlan, &enginePlan}) {
        if (!plan->leftAlone.isEmpty()) {
            const QString note = QString(plan->leftAlone).replace(OthersSaid, others);
            ctx.log().record("playlist-order: " + note.toStdString());
            ctx.addSummaryNote(note);
        }
    }
    if (done == 0) {
        // A library that said why it kept its own order (its note above)
        // makes this one left alone, and the summary points at the note;
        // nothing left alone means every library had the order already,
        // an ordinary skip.
        const bool noted = !pdbPlan.leftAlone.isEmpty() || !oneLibraryPlan.leftAlone.isEmpty()
                           || !enginePlan.leftAlone.isEmpty();
        ctx.log().record("playlist-order: " + name + " written nowhere, " + (noted ? "left alone" : "skipped"));
        return noted ? ChangeOutcome::leaveAlone() : ChangeOutcome::skip();
    }
    ctx.log().record("playlist-order: put " + name + " in the order shown in " + std::to_string(done) + " libraries");
    return ChangeOutcome::success();
}

CreateFolderChange::CreateFolderChange(QString pioneerRoot, QString enginePath, std::string name, QStringList libraries,
                                       std::vector<std::string> parent)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_name(std::move(name)),
      m_libraries(std::move(libraries)), m_parent(std::move(parent))
{
}

QString CreateFolderChange::idFor(const std::string &path)
{
    return QStringLiteral("addcue:create-folder:") + QString::fromStdString(path);
}

std::string CreateFolderChange::path() const
{
    return m_parent.empty() ? m_name : spokenTitles(m_parent) + "/" + m_name;
}

QStringList CreateFolderChange::playlistNamesReliedOn() const
{
    QStringList names{QString::fromStdString(path())};
    if (!m_parent.empty()) {
        names << QString::fromStdString(spokenTitles(m_parent));
    }
    return names;
}

QString CreateFolderChange::id() const
{
    return idFor(path());
}

QString CreateFolderChange::owner() const
{
    return QStringLiteral("addcue");
}

QString CreateFolderChange::description() const
{
    if (m_parent.empty()) {
        return QStringLiteral("Create the folder \"%1\"").arg(QString::fromStdString(m_name));
    }
    return QStringLiteral("Create the folder \"%1\" in \"%2\"")
        .arg(QString::fromStdString(m_name), QString::fromStdString(spokenTitles(m_parent)));
}

QString CreateFolderChange::subject() const
{
    return QString::fromStdString(m_name);
}

QString CreateFolderChange::playlistEdited() const
{
    return QString::fromStdString(path());
}

QString CreateFolderChange::unit() const
{
    return QStringLiteral("folders");
}

QString CreateFolderChange::verb() const
{
    return QStringLiteral("created");
}

QStringList CreateFolderChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> CreateFolderChange::filesToBackup(SaveContext &) const
{
    return backupsFor(m_libraries, m_pioneerRoot, m_enginePath, FolderLabel, /*writesMarks=*/true);
}

ChangeOutcome CreateFolderChange::apply(SaveContext &ctx)
{
    if (!writableName(m_name)) {
        return ChangeOutcome::failure(QStringLiteral("\"%1\" cannot be a folder name: a name must not be empty, must "
                                                     "not start or end with a space, and must not hold \"/\" or "
                                                     "\";\". Choose another name.")
                                          .arg(QString::fromStdString(m_name)));
    }
    if (std::any_of(m_parent.begin(), m_parent.end(), [](const std::string &t) { return t.empty(); })) {
        return ChangeOutcome::failure(QStringLiteral("The folder \"%1\" is not created, nothing was changed: the "
                                                     "folder to create it in was not named. Choose the folder again, "
                                                     "then create it.")
                                          .arg(QString::fromStdString(m_name)));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string spoken = path();
    const std::string target = spokenTitles(m_parent);
    // Where the name is looked for, as a person reads it.
    const std::string level = m_parent.empty() ? std::string("at the top level") : "in \"" + target + "\"";
    std::vector<std::string> refused;
    std::vector<std::string> leftAlone;
    // rekordbox or OneLibrary has the folder: what tells an empty Engine
    // playlist of that name apart as the same folder.
    bool folderElsewhere = false;
    // The library that calls the parent a playlist: what decides for an
    // empty Engine row of its titles. Its own refusal already says so.
    std::string playlistElsewhere;
    bool playlistSaid = false;
    // A rekordbox or OneLibrary tree: the parent found by titles (a move's
    // target rules), then what it holds under the name: nothing (write),
    // a folder (left alone), a playlist (refused). nullopt: not written.
    const auto planTree = [&](const std::string &library, const auto &tree) -> std::optional<std::int64_t> {
        std::int64_t parentId = 0;
        if (!m_parent.empty()) {
            const auto parents = playlistNodesByTitles(tree, m_parent);
            if (parents.empty()) {
                refused.push_back(library + " has no folder \"" + target + "\" to create it in; create that folder "
                                  + "there first");
                return std::nullopt;
            }
            if (parents.size() > 1) {
                refused.push_back(library + " has " + std::to_string(parents.size()) + " folders named \"" + target
                                  + "\"; rename all but one of them first");
                return std::nullopt;
            }
            if (!parents.front().isFolder) {
                refused.push_back(library + "'s \"" + target + "\" is a playlist, not a folder, so nothing can go "
                                  + "inside it; choose a folder");
                playlistSaid = true;
                if (playlistElsewhere.empty()) {
                    playlistElsewhere = library;
                }
                return std::nullopt;
            }
            parentId = static_cast<std::int64_t>(parents.front().id);
        }
        for (const auto &n : tree) {
            if (static_cast<std::int64_t>(n.parentId) == parentId && n.name == m_name) {
                if (n.isFolder) {
                    folderElsewhere = true;
                    leftAlone.push_back(library + " has that folder already");
                } else {
                    refused.push_back(library + " has a playlist of that name " + level + "; rename it, or choose "
                                      + "another name for the folder");
                }
                return std::nullopt;
            }
        }
        for (const auto &[id, spelled] : idsAndPaths(tree)) {
            if (spelled == spoken) {
                refused.push_back(readsTheSame(library, spoken));
                return std::nullopt;
            }
        }
        return parentId;
    };
    std::optional<std::int64_t> pdbParent;
    std::optional<std::int64_t> oneLibraryParent;
    bool engineWrite = false;
    std::vector<std::string> engineTitles = m_parent;
    engineTitles.push_back(m_name);
    int done = 0;
    try {
        if (m_libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, FolderLabel);
            pdbParent = planTree("rekordbox", sharedPdbRows(ctx, session).playlistTree());
        }
        if (m_libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), FolderLabel);
            oneLibraryParent = planTree("OneLibrary", sharedOneLibraryWriter(ctx, pioneer).playlistTree());
        }
        if (m_libraries.contains(QStringLiteral("engine"))) {
            namespace engine = infrastructure::engine;
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, FolderLabel);
            const std::string root = session.writeRoot();
            bool parentFits = true;
            if (!m_parent.empty()) {
                // A move's target rules: Engine has no folder type. A row
                // holding tracks is a playlist, and one holding playlists
                // too is a mix Seabass leaves as it is. An empty row is
                // what rekordbox or OneLibrary call it, else undecided.
                parentFits = false;
                const auto parents = djsEnginePlaylistsByTitles(session, m_parent);
                if (parents.empty()) {
                    refused.push_back("Engine DJ has no folder \"" + target + "\" to create it in; create that "
                                      + "folder there first");
                } else if (parents.size() > 1) {
                    refused.push_back("Engine DJ has " + std::to_string(parents.size()) + " folders named \"" + target
                                      + "\"; rename all but one of them first");
                } else {
                    const bool children = !engine::enginePlaylistPathsBelowId(root, parents.front()).empty();
                    const bool tracks = !engine::engineTrackIdsInPlaylistById(root, parents.front()).empty();
                    if (tracks && !children) {
                        refused.push_back("Engine DJ's \"" + target + "\" is a playlist with tracks, not a folder, "
                                          + "so nothing can go inside it; choose a folder");
                    } else if (tracks) {
                        refused.push_back("Engine DJ's \"" + target + "\" holds tracks as well as playlists, and "
                                          + "Seabass leaves such a row as it is; choose a folder");
                    } else if (!children && !playlistElsewhere.empty()) {
                        if (!playlistSaid) {
                            refused.push_back(playlistElsewhere + " has \"" + target + "\" as a playlist, and that "
                                              + "decides for Engine DJ's empty \"" + target + "\"; choose a folder");
                        }
                    } else {
                        parentFits = true;
                    }
                }
            }
            if (parentFits) {
                const auto ids = djsEnginePlaylistsByTitles(session, engineTitles);
                engineWrite = ids.empty();
                if (engineWrite && !engine::enginePlaylistIdsAtPath(root, spoken).empty()) {
                    refused.push_back(readsTheSame("Engine DJ", spoken));
                    engineWrite = false;
                }
                // Engine has no folder type: a row holding tracks is a
                // playlist; one holding only playlists is the folder; an
                // empty one is the folder where rekordbox or OneLibrary has
                // it, and else a row of that name, so a name clash. Two
                // rows of the name: which one is the folder is a guess.
                if (ids.size() > 1) {
                    refused.push_back("Engine DJ has " + std::to_string(ids.size()) + " rows named \"" + m_name + "\" "
                                      + level + "; rename all but one of them first");
                } else if (!ids.empty()) {
                    const bool childless = engine::enginePlaylistPathsBelowId(root, ids.front()).empty();
                    if (!engine::engineTrackIdsInPlaylistById(root, ids.front()).empty()) {
                        refused.push_back("Engine DJ has a playlist of that name " + level + "; rename it, or choose "
                                          + "another name for the folder");
                    } else if (childless && !folderElsewhere) {
                        if (refused.empty()) {
                            refused.push_back("Engine DJ already has \"" + m_name + "\" " + level + "; choose another "
                                              + "name for the folder");
                        }
                    } else {
                        leftAlone.push_back("Engine DJ has that folder already");
                    }
                }
            }
        }
        if (!refused.empty()) {
            std::string joined;
            for (const auto &why : refused) {
                ctx.log().record("folder-create: \"" + spoken + "\" not created anywhere: " + why);
                joined += (joined.empty() ? "" : "; ") + why;
            }
            const QString headline = m_parent.empty()
                                         ? QStringLiteral("The folder \"%1\" is not created").arg(QString::fromStdString(m_name))
                                         : QStringLiteral("The folder \"%1\" is not created in \"%2\"")
                                               .arg(QString::fromStdString(m_name), QString::fromStdString(target));
            return ChangeOutcome::failure(QStringLiteral("%1, nothing was changed: %2. Discard the staged changes, "
                                                         "then create the folder again once that is done.")
                                              .arg(headline, QString::fromStdString(joined)));
        }
        if (pdbParent) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, FolderLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            rows.createPlaylist(static_cast<uint32_t>(*pdbParent), m_name, true);
            rows.endEdit();
            session.noteItemApplied();
            ++done;
        }
        if (oneLibraryParent) {
            sharedOneLibraryWriter(ctx, pioneer).createPlaylistUnder(*oneLibraryParent, m_name, true);
            ++done;
        }
        if (engineWrite) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, FolderLabel);
            createEnginePlaylistMarkingFolders(ctx, m_enginePath.toStdString(), session.writeRoot(), engineTitles,
                                               /*spellingMayRepeat=*/false, /*folderLast=*/true, FolderLabel);
            session.noteItemApplied();
            ++done;
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("folder-create: \"" + spoken + "\" not created there: " + why);
    }
    if (done == 0) {
        ctx.log().record("folder-create: \"" + spoken + "\" is in every library already, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("folder-create: created \"" + spoken + "\" in " + std::to_string(done) + " libraries");
    return ChangeOutcome::success();
}

DeleteFolderChange::DeleteFolderChange(QString pioneerRoot, QString enginePath, std::vector<std::string> titles,
                                       QStringList libraries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_titles(std::move(titles)),
      m_libraries(std::move(libraries))
{
}

QString DeleteFolderChange::idFor(const std::string &path)
{
    return QStringLiteral("addcue:delete-folder:") + QString::fromStdString(path);
}

QStringList DeleteFolderChange::playlistNamesReliedOn() const
{
    return {QString::fromStdString(spokenTitles(m_titles))};
}

QString DeleteFolderChange::id() const
{
    return idFor(spokenTitles(m_titles));
}

QString DeleteFolderChange::owner() const
{
    return QStringLiteral("addcue");
}

QString DeleteFolderChange::description() const
{
    return QStringLiteral("Delete the folder \"%1\"").arg(QString::fromStdString(spokenTitles(m_titles)));
}

QString DeleteFolderChange::subject() const
{
    return m_titles.empty() ? QString() : QString::fromStdString(m_titles.back());
}

QString DeleteFolderChange::playlistEdited() const
{
    return QString::fromStdString(spokenTitles(m_titles));
}

QString DeleteFolderChange::unit() const
{
    return QStringLiteral("folders");
}

QString DeleteFolderChange::verb() const
{
    return QStringLiteral("deleted");
}

QStringList DeleteFolderChange::formatsTouched() const
{
    return touched(m_libraries);
}

std::vector<BackupTarget> DeleteFolderChange::filesToBackup(SaveContext &) const
{
    auto targets = backupsFor(m_libraries, m_pioneerRoot, m_enginePath, FolderDeleteLabel, /*writesMarks=*/true);
    // #361: a Pioneer folder's pairing with its "<name> tracks" playlist
    // follows the folder, or goes with it.
    if (m_libraries.contains(QStringLiteral("rekordbox")) || m_libraries.contains(QStringLiteral("onelibrary"))) {
        targets.push_back(tracksChildrenBackup(m_pioneerRoot, FolderDeleteLabel));
    }
    return targets;
}

bool DeleteFolderChange::playlistsGone() const
{
    // Written in the save's second half, after the first deleted them.
    return m_guard && !m_guard->playlistIds.isEmpty();
}

void DeleteFolderChange::beforeSave(SaveContext &ctx)
{
    // Read only: nothing is written before the first change applies.
    m_guardRefusal = m_guard ? folderGuardRefusal(ctx, *m_guard, true) : QString();
}

QString DeleteFolderChange::leftByOtherEdits(const QStringList &stillPending) const
{
    // Said once, by the folder the user chose; and only when its playlists
    // are deleted, none of them still waiting.
    if (!playlistsGone() || m_guard->titles != m_titles
        || std::any_of(m_guard->playlistIds.begin(), m_guard->playlistIds.end(),
                       [&](const QString &id) { return stillPending.contains(id); })) {
        return {};
    }
    return QStringLiteral("The playlists inside \"%1\" are deleted already and the folder is not. To bring them "
                          "back instead, keep the folder (its menu, Keep this folder), discard what else still "
                          "waits, then use Undo Last Save; that takes back the rest of this save too.")
        .arg(QString::fromStdString(spokenTitles(m_titles)));
}

ChangeOutcome DeleteFolderChange::apply(SaveContext &ctx)
{
    if (m_titles.empty()
        || std::any_of(m_titles.begin(), m_titles.end(), [](const std::string &t) { return t.empty(); })) {
        return ChangeOutcome::failure(QStringLiteral("A folder was not deleted, nothing was changed: Seabass was not "
                                                     "told which folder. Choose the folder again, then delete it."));
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string spoken = spokenTitles(m_titles);
    // Its playlists deleted by the save's first half, the folder is not
    // "nothing changed": the save's summary says what is, and the way back.
    const QString notDeleted = playlistsGone()
                                   ? QStringLiteral("The folder \"%1\" is not deleted: %2.")
                                   : QStringLiteral("The folder \"%1\" is not deleted, nothing of it was changed: %2.");
    if (!m_guardRefusal.isEmpty()) {
        ctx.log().record("folder-delete: \"" + spoken + "\" refused before writing: " + m_guardRefusal.toStdString());
        return ChangeOutcome::failure(
            notDeleted.arg(QString::fromStdString(spoken), m_guardRefusal)
            + QStringLiteral(" Keep the folder (its menu, Keep this folder), then choose Delete folder again to see "
                             "what it holds."));
    }
    std::vector<std::string> refused;
    std::vector<std::string> leftAlone;
    // A rekordbox or OneLibrary tree: the one folder of these titles,
    // empty. nullopt: not written there (none, or refused).
    const auto planTree = [&](const std::string &library, const auto &tree) -> std::optional<std::int64_t> {
        const auto nodes = playlistNodesByTitles(tree, m_titles);
        if (nodes.empty()) {
            leftAlone.push_back(library + " has no such folder");
            return std::nullopt;
        }
        if (nodes.size() > 1) {
            refused.push_back(library + " has " + std::to_string(nodes.size()) + " folders named \"" + spoken
                              + "\"; rename all but one of them first");
            return std::nullopt;
        }
        if (!nodes.front().isFolder) {
            refused.push_back(library + "'s \"" + spoken + "\" is a playlist, not a folder; delete it as a playlist");
            return std::nullopt;
        }
        const auto id = nodes.front().id;
        if (std::any_of(tree.begin(), tree.end(), [&](const auto &n) { return n.parentId == id; })) {
            refused.push_back(library + "'s \"" + spoken + "\" still holds playlists or folders");
            return std::nullopt;
        }
        return static_cast<std::int64_t>(id);
    };
    std::optional<std::int64_t> pdbId;
    std::optional<std::int64_t> oneLibraryId;
    std::optional<std::int64_t> engineId;
    int done = 0;
    try {
        if (m_libraries.contains(QStringLiteral("rekordbox"))) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, FolderDeleteLabel);
            pdbId = planTree("rekordbox", sharedPdbRows(ctx, session).playlistTree());
        }
        if (m_libraries.contains(QStringLiteral("onelibrary"))) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), FolderDeleteLabel);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            oneLibraryId = planTree("OneLibrary", writer.playlistTree());
            // OneLibrary deletes by path: a title holding a "/" would
            // spell another node too.
            if (oneLibraryId && writer.playlistCountAtPath(spoken) != 1) {
                refused.push_back("OneLibrary has more than one playlist or folder spelled \"" + spoken
                                  + "\"; rename all but one of them first");
                oneLibraryId.reset();
            }
        }
        if (m_libraries.contains(QStringLiteral("engine"))) {
            namespace engine = infrastructure::engine;
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, FolderDeleteLabel);
            const std::string root = session.writeRoot();
            const auto ids = djsEnginePlaylistsByTitles(session, m_titles);
            if (ids.empty()) {
                leftAlone.push_back("Engine DJ has no such folder");
            } else if (ids.size() > 1) {
                refused.push_back("Engine DJ has " + std::to_string(ids.size()) + " rows named \"" + spoken
                                  + "\"; rename all but one of them first");
            } else if (!engine::enginePlaylistPathsBelowId(root, ids.front()).empty()) {
                refused.push_back("Engine DJ's \"" + spoken + "\" still holds playlists");
            } else if (!engine::engineTrackIdsInPlaylistById(root, ids.front()).empty()) {
                // Deleting it would take its track list along unasked.
                refused.push_back("Engine DJ's \"" + spoken + "\" lists tracks of its own, which deleting the "
                                  + "folder would take along; delete or rename that playlist on its own first");
            } else {
                engineId = ids.front();
            }
        }
        if (!refused.empty()) {
            std::string joined;
            for (const auto &why : refused) {
                ctx.log().record("folder-delete: \"" + spoken + "\" not deleted anywhere: " + why);
                joined += (joined.empty() ? "" : "; ") + why;
            }
            return ChangeOutcome::failure(notDeleted.arg(QString::fromStdString(spoken), QString::fromStdString(joined))
                                          + QStringLiteral(" Keep the folder (its menu, Keep this folder); once "
                                                           "that is put right, delete it again."));
        }
        // #361: a deleted folder's pairing with its "<name> tracks"
        // playlist goes in the same save. Left behind, it would name
        // whatever folder export.pdb gives the id next. Read before the
        // first write, so a list Seabass cannot read changes nothing.
        std::optional<TracksChildren> children;
        if (pdbId || oneLibraryId) {
            children = tracksChildrenOf(ctx, stickRootOfPioneer(m_pioneerRoot));
        }
        if (pdbId) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, 1, FolderDeleteLabel);
            infrastructure::rekordbox::PdbRowWriter &rows = sharedPdbRows(ctx, session);
            if (rows.deletePlaylist(static_cast<uint32_t>(*pdbId)) == 0) {
                throw std::runtime_error("rekordbox did not delete the folder \"" + spoken + "\": it was there and empty a "
                                         "moment before, so its file did not take the change. Seabass puts the "
                                         "stick back as it was before this save. Open Browse Library again, "
                                         "then delete the folder once more.");
            }
            rows.endEdit();
            session.noteItemApplied();
            ++done;
        }
        if (oneLibraryId) {
            if (sharedOneLibraryWriter(ctx, pioneer).deletePlaylist(spoken) == 0) {
                throw std::runtime_error("OneLibrary did not delete the folder \"" + spoken + "\": it was there and empty a "
                                         "moment before, so its file did not take the change. Seabass puts the "
                                         "stick back as it was before this save. Open Browse Library again, "
                                         "then delete the folder once more.");
            }
            ++done;
        }
        if (engineId) {
            FormatWriteSession &session =
                sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), 1, FolderDeleteLabel);
            if (infrastructure::engine::deleteEnginePlaylistById(session.writeRoot(), *engineId) <= 0) {
                throw std::runtime_error("Engine DJ did not delete the folder \"" + spoken + "\": it was there and empty a "
                                         "moment before, so its file did not take the change. Seabass puts the "
                                         "stick back as it was before this save. Open Browse Library again, "
                                         "then delete the folder once more.");
            }
            session.noteItemApplied();
            ++done;
        }
        if (children) {
            const auto pairsBefore = children->pairs.size();
            std::erase_if(children->pairs, [&](const domain::PlaylistTracksChild &p) {
                return (pdbId && p.format == "rekordbox" && p.folderId == *pdbId)
                       || (oneLibraryId && p.format == "onelibrary" && p.folderId == *oneLibraryId);
            });
            if (children->pairs.size() != pairsBefore) {
                ctx.log().record("folder-delete: \"" + spoken + "\" no longer paired with an Engine playlist");
                stageTracksChildren(ctx, stickRootOfPioneer(m_pioneerRoot), std::move(children->pairs));
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    for (const auto &why : leftAlone) {
        ctx.log().record("folder-delete: \"" + spoken + "\" not deleted there: " + why);
    }
    if (done == 0) {
        ctx.log().record("folder-delete: \"" + spoken + "\" is in no library, skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record("folder-delete: deleted \"" + spoken + "\" from " + std::to_string(done) + " libraries");
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
