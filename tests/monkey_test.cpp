// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A seeded random walk over one scratch stick (stage 1 of the monkey
// test). Each seed makes a list of steps up front: playlist edits saved
// through the real LibraryEditSession, Sync after Rekordbox Export with
// its default ticks, a player change in Engine and a rekordbox change
// made with Seabass's own writers (a rating or comment; on the player a
// playlist created, renamed, deleted, reordered, a track added or taken
// out; in rekordbox a playlist renamed and exported again), a new
// session, a look that ticks nothing, and clicks on the page as the app
// runs it (nothing ticked at opening, every choice staged at once). Every
// catalog is read before and after each step, and the
// rules below are checked against what the step was allowed to touch.
//
// Rules:
//   0  the harness itself: a wait that ran out, a path outside scratch.
//   1  nothing outside the step's touched set changes.
//   2  a change made outside Seabass is never overwritten.
//   3  right after a Seabass save or sync, a look proposes nothing new;
//      after an outside change it proposes only things about that
//      change, blamed on the side that made it.
//   5  every catalog reads, every membership names a listed playlist,
//      no Engine entry points to a missing track.
//   6  a playlist step that saved did what it promised.
//   7  after every click on the page, what is staged is what is ticked.
//
// On a failure the steps are shrunk (ddmin, each try on a fresh stick)
// and printed as a SEABASS_MONKEY_REPLAY line.
//
// Environment: SEABASS_MONKEY_SEEDS (3), SEABASS_MONKEY_STEPS (25),
// SEABASS_MONKEY_FIRST_SEED (1), SEABASS_MONKEY_REPLAY (a printed step
// row, run once without shrinking), SEABASS_MONKEY_AUDIO (track import,
// not in stage 1: the fixture carries no audio), SEABASS_MONKEY_SHOWN (1:
// adds, removes and moves are made as Browse makes them, shown in
// rekordbox, so a save writes the shown list's whole order; 0: by index
// alone, as no page of the app makes them).

#include <QCoreApplication>
#include <QEvent>
#include <QSignalSpy>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// The OneLibrary headers come first: they declare names that sqlite3.h, pulled in by the Engine headers
// below, defines as macros.
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "domain/playlist_path.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::domain::EngineUpdateReason;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::LibraryEditSession;
using seabass::gui::PendingChange;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::RekordboxExportSyncListModel;
using Section = RekordboxExportSyncListModel::Section;
using Row = RekordboxExportSyncListModel::Row;
namespace fs = std::filesystem;
namespace testing = seabass::testing;
namespace domain = seabass::domain;
namespace gui = seabass::gui;

namespace
{

constexpr int WaitMs = 120000;
constexpr int ShrinkReplays = 40;
const QString StickLabel = QStringLiteral("MONKEY");

// Steps ---------------------------------------------------------------

enum class Kind { Add, Remove, Move, Rename, Create, Delete, Sync, Player, Rekordbox, Session, Look, PlayerList, RekordboxList, Clicks };
constexpr int KindCount = 14;
// Those a seed draws from: Clicks come beside them, so a seed walks as before.
constexpr int DrawnKinds = 13;
const char *const KindNames[KindCount] = {"add",  "remove", "move",      "rename",  "create", "delete",     "sync",
                                          "player", "rekordbox", "session", "look", "playerlist", "rekordboxlist", "clicks"};

bool isOutside(Kind kind)
{
    return kind == Kind::Player || kind == Kind::Rekordbox || kind == Kind::PlayerList || kind == Kind::RekordboxList;
}

// Whether playlist edits name the library they were made in, as Browse's
// do (SEABASS_MONKEY_SHOWN, on unless 0).
bool shownAsBrowse()
{
    static const bool shown = qgetenv("SEABASS_MONKEY_SHOWN") != "0";
    return shown;
}

struct Step
{
    Kind kind = Kind::Look;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t c = 0;
};

std::string stepText(const Step &step)
{
    return std::string(KindNames[static_cast<int>(step.kind)]) + ":" + std::to_string(step.a) + ":"
        + std::to_string(step.b) + ":" + std::to_string(step.c);
}

std::string stepsText(const std::vector<Step> &steps)
{
    std::string text;
    for (const Step &step : steps) {
        if (!text.empty()) {
            text += ',';
        }
        text += stepText(step);
    }
    return text;
}

std::optional<Step> parseStep(const std::string &text)
{
    std::vector<std::string> fields;
    std::string field;
    std::istringstream in(text);
    while (std::getline(in, field, ':')) {
        fields.push_back(field);
    }
    if (fields.size() != 4) {
        return std::nullopt;
    }
    Step step;
    bool known = false;
    for (int k = 0; k < KindCount; ++k) {
        if (fields[0] == KindNames[k]) {
            step.kind = static_cast<Kind>(k);
            known = true;
        }
    }
    if (!known) {
        return std::nullopt;
    }
    try {
        step.a = static_cast<std::uint32_t>(std::stoul(fields[1]));
        step.b = static_cast<std::uint32_t>(std::stoul(fields[2]));
        step.c = static_cast<std::uint32_t>(std::stoul(fields[3]));
    } catch (const std::exception &) {
        return std::nullopt;
    }
    return step;
}

std::optional<std::vector<Step>> parseSteps(const std::string &text)
{
    std::vector<Step> steps;
    std::string item;
    std::istringstream in(text);
    while (std::getline(in, item, ',')) {
        if (item.empty()) {
            continue;
        }
        const auto step = parseStep(item);
        if (!step) {
            std::cerr << "monkey: cannot read step '" << item << "'\n";
            return std::nullopt;
        }
        steps.push_back(*step);
    }
    return steps;
}

// From the seed alone, never the clock. Modulo rather than a
// distribution, so a seed walks the same on every standard library.
std::vector<Step> generateSteps(std::uint64_t seed, int count)
{
    std::mt19937_64 rng(seed);
    std::vector<Step> steps;
    while (static_cast<int>(steps.size()) < count) {
        Step step;
        step.kind = static_cast<Kind>(rng() % DrawnKinds);
        step.a = static_cast<std::uint32_t>(rng() % 10000);
        step.b = static_cast<std::uint32_t>(rng() % 10000);
        step.c = static_cast<std::uint32_t>(rng() % 1000);
        steps.push_back(step);
        if (isOutside(step.kind) &&(rng() % 2) == 0 && static_cast<int>(steps.size()) < count) {
            Step sync;
            sync.kind = Kind::Sync;
            sync.a = static_cast<std::uint32_t>(rng() % 10000);
            steps.push_back(sync);
        }
    }
    // Clicks after every sixth, from a stream of their own.
    std::mt19937_64 clicks(seed + 1000003);
    std::vector<Step> all;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        all.push_back(steps[i]);
        if (i % 6 == 5) {
            Step step;
            step.kind = Kind::Clicks;
            step.a = static_cast<std::uint32_t>(clicks() % 10000);
            all.push_back(step);
        }
    }
    return all;
}

// Snapshots -----------------------------------------------------------

std::string lowered(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return text;
}

// The lowercase file name, what an item key and a catalog row are paired
// on here: a pathKey's exact spelling is the baseline's business.
std::string fileNameLower(const std::string &path)
{
    const auto slash = path.find_last_of("/\\");
    return lowered(slash == std::string::npos ? path : path.substr(slash + 1));
}

std::string joined(std::vector<std::string> values)
{
    std::sort(values.begin(), values.end());
    std::string text;
    for (const auto &value : values) {
        text += value;
        text += '|';
    }
    return text;
}

struct TrackFacts
{
    std::vector<std::string> ratings;
    std::vector<std::string> comments;
    std::vector<std::string> cues;  // one fingerprint per row
    std::string sourceId;           // the first row's
    std::string title;
    std::string filePath;  // as the reader gave it, for the playlist changes
};

struct CatalogSnapshot
{
    bool ok = false;
    std::string error;
    std::map<std::string, TrackFacts> tracks;                   // by stick-relative path
    std::map<std::string, std::vector<std::string>> playlists;  // list -> members in order
    std::set<std::string> nodes;                                // every node, folders too
    std::set<std::string> lists;                                // the nodes that hold tracks
    std::map<std::string, std::vector<std::string>> titles;     // node -> titles
    std::set<std::string> membershipNames;
};

struct Snapshot
{
    std::map<std::string, CatalogSnapshot> catalogs;
    std::int64_t engineDangling = 0;
};

enum class Field { TrackSet, Rating, Comment, Cues, Playlist, Node };
const char *fieldName(Field field)
{
    switch (field) {
    case Field::TrackSet:
        return "track";
    case Field::Rating:
        return "rating";
    case Field::Comment:
        return "comment";
    case Field::Cues:
        return "cues";
    case Field::Playlist:
        return "playlist";
    case Field::Node:
        return "node";
    }
    return "?";
}

struct Diff
{
    std::string catalog;
    Field field = Field::TrackSet;
    std::string subject;  // a stick-relative path or a playlist path
};

std::string diffText(const Diff &diff)
{
    return diff.catalog + " " + fieldName(diff.field) + " " + diff.subject;
}

std::string cueFingerprint(const char *side, const domain::CuePoint &cue)
{
    std::ostringstream out;
    out << side << (cue.kind == domain::CuePoint::Kind::Hot ? "h" : "m") << cue.hotCueNumber << "@"
        << std::llround(cue.positionMs);
    if (cue.isLoop) {
        out << "-" << std::llround(cue.loopEndMs);
    }
    return out.str();
}

std::string ratingText(std::optional<int> rating)
{
    const auto effective = domain::effectiveRating(rating);
    return effective ? std::to_string(*effective) : std::string("none");
}

struct Stick
{
    testing::EngineChangeStick paths;
    std::vector<std::string> catalogs;  // the ones on this stick
    QStringList libraries;
};

// A path as UTF-8 with forward slashes on every platform.
std::string genericUtf8(const fs::path &path)
{
    std::string text = pathToUtf8(path);
    std::replace(text.begin(), text.end(), '\\', '/');
    return text;
}

std::string relativeOf(const fs::path &root, const std::string &filePath)
{
    const std::string rootText = genericUtf8(root.lexically_normal());
    const std::string fileText = genericUtf8(pathFromUtf8(filePath).lexically_normal());
    if (fileText.size() > rootText.size() + 1 && fileText.compare(0, rootText.size(), rootText) == 0
        && fileText[rootText.size()] == '/') {
        return fileText.substr(rootText.size() + 1);
    }
    return fileText;
}

CatalogSnapshot readCatalog(const Stick &stick, const std::string &catalog)
{
    CatalogSnapshot snap;
    const std::string pioneer = pathToUtf8(stick.paths.pioneer);
    const std::string engine = stick.paths.engineUtf8();
    std::vector<domain::Track> tracks;
    try {
        if (catalog == "rekordbox") {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneer);
            tracks = seabass::application::ScanLibrary(reader).execute();
        } else if (catalog == "onelibrary") {
            seabass::infrastructure::onelibrary::OneLibraryReader reader(pioneer);
            tracks = seabass::application::ScanLibrary(reader).execute();
        } else {
            seabass::infrastructure::engine::LibdjinteropEngineReader reader(engine);
            tracks = seabass::application::ScanLibrary(reader).execute();
        }
    } catch (const std::exception &e) {
        snap.error = std::string("tracks unreadable: ") + e.what();
        return snap;
    }
    const auto read = gui::playlistPathsIn(catalog, catalog == "engine" ? engine : pioneer);
    if (!read.error.empty()) {
        snap.error = "playlists unreadable: " + read.error;
        return snap;
    }
    for (const auto &node : read.nodes) {
        snap.nodes.insert(node.path);
        snap.titles[node.path] = node.titles;
    }
    for (const auto &path : read.paths) {
        snap.lists.insert(path);
        snap.playlists[path];  // an empty list is a list too
    }

    std::map<std::string, std::vector<std::pair<int, std::string>>> members;
    for (const domain::Track &track : tracks) {
        const std::string rel =
            track.filePath.empty() ? "unresolved:" + track.sourceId : relativeOf(stick.paths.root, track.filePath);
        TrackFacts &facts = snap.tracks[rel];
        if (facts.ratings.empty()) {
            facts.sourceId = track.sourceId;
            facts.title = track.title;
            facts.filePath = track.filePath;
        }
        facts.ratings.push_back(ratingText(track.rating));
        facts.comments.push_back(track.comment);
        std::vector<std::string> cues;
        for (const auto &cue : track.cues) {
            cues.push_back(cueFingerprint("c", cue));
        }
        for (const auto &cue : track.engineCues) {
            cues.push_back(cueFingerprint("e", cue));
        }
        facts.cues.push_back(joined(cues));
        for (const auto &membership : track.playlists) {
            snap.membershipNames.insert(membership.name);
            members[membership.name].emplace_back(membership.position, rel);
        }
    }
    for (auto &[name, entries] : members) {
        std::stable_sort(entries.begin(), entries.end());
        auto &list = snap.playlists[name];
        list.clear();
        for (const auto &entry : entries) {
            list.push_back(entry.second);
        }
    }
    for (auto &[rel, facts] : snap.tracks) {
        std::sort(facts.ratings.begin(), facts.ratings.end());
        std::sort(facts.comments.begin(), facts.comments.end());
        std::sort(facts.cues.begin(), facts.cues.end());
    }
    snap.ok = true;
    return snap;
}

// Engine entries whose track is gone, counted on a copy so the probe
// never opens the stick's own database.
std::int64_t engineDanglingEntries(const Stick &stick, const fs::path &probeDir)
{
    std::error_code ec;
    fs::create_directories(probeDir, ec);
    const fs::path db = pathFromUtf8(stick.paths.db);
    const fs::path copy = probeDir / "m.db";
    fs::remove(probeDir / "m.db-wal", ec);
    fs::remove(probeDir / "m.db-shm", ec);
    fs::copy_file(db, copy, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        return -1;
    }
    const fs::path wal = db.parent_path() / "m.db-wal";
    if (fs::exists(wal)) {
        fs::copy_file(wal, probeDir / "m.db-wal", fs::copy_options::overwrite_existing, ec);
    }
    return testing::sqlScalar(pathToUtf8(copy),
                              "SELECT COUNT(*) FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
                              "LEFT JOIN Track t ON t.id = e.trackId WHERE t.id IS NULL AND e.trackId > 0");
}

Snapshot takeSnapshot(const Stick &stick, const fs::path &probeDir)
{
    Snapshot snap;
    for (const auto &catalog : stick.catalogs) {
        snap.catalogs[catalog] = readCatalog(stick, catalog);
    }
    snap.engineDangling = engineDanglingEntries(stick, probeDir);
    return snap;
}

std::vector<Diff> diffSnapshots(const Snapshot &before, const Snapshot &after)
{
    std::vector<Diff> diffs;
    for (const auto &[catalog, a] : before.catalogs) {
        const auto found = after.catalogs.find(catalog);
        if (found == after.catalogs.end() || !a.ok || !found->second.ok) {
            continue;  // rule 5's business
        }
        const CatalogSnapshot &b = found->second;
        std::set<std::string> rels;
        for (const auto &entry : a.tracks) {
            rels.insert(entry.first);
        }
        for (const auto &entry : b.tracks) {
            rels.insert(entry.first);
        }
        for (const auto &rel : rels) {
            const auto x = a.tracks.find(rel);
            const auto y = b.tracks.find(rel);
            if (x == a.tracks.end() || y == b.tracks.end() || x->second.ratings.size() != y->second.ratings.size()) {
                diffs.push_back({catalog, Field::TrackSet, rel});
                continue;
            }
            if (x->second.ratings != y->second.ratings) {
                diffs.push_back({catalog, Field::Rating, rel});
            }
            if (x->second.comments != y->second.comments) {
                diffs.push_back({catalog, Field::Comment, rel});
            }
            if (x->second.cues != y->second.cues) {
                diffs.push_back({catalog, Field::Cues, rel});
            }
        }
        std::set<std::string> lists;
        for (const auto &entry : a.playlists) {
            lists.insert(entry.first);
        }
        for (const auto &entry : b.playlists) {
            lists.insert(entry.first);
        }
        for (const auto &list : lists) {
            const auto x = a.playlists.find(list);
            const auto y = b.playlists.find(list);
            if (x == a.playlists.end() || y == b.playlists.end() || x->second != y->second) {
                diffs.push_back({catalog, Field::Playlist, list});
            }
        }
        std::vector<std::string> nodeChanges;
        std::set_symmetric_difference(a.nodes.begin(), a.nodes.end(), b.nodes.begin(), b.nodes.end(),
                                      std::back_inserter(nodeChanges));
        for (const auto &node : nodeChanges) {
            diffs.push_back({catalog, Field::Node, node});
        }
    }
    return diffs;
}

// Rule 5 on one snapshot, as sentences; only the ones not there at the
// start fail.
std::set<std::string> structureViolations(const Snapshot &snap)
{
    std::set<std::string> violations;
    for (const auto &[catalog, c] : snap.catalogs) {
        if (!c.ok) {
            violations.insert(catalog + ": " + c.error);
            continue;
        }
        for (const auto &name : c.membershipNames) {
            if (!c.nodes.contains(name)) {
                violations.insert(catalog + ": a track is a member of '" + name + "', which is not a playlist there");
            }
        }
    }
    if (snap.engineDangling < 0) {
        violations.insert("engine: the database could not be copied to count its entries");
    }
    return violations;
}

std::optional<std::string> valueOf(const Snapshot &snap, const std::string &catalog, const std::string &rel, Field field)
{
    const auto c = snap.catalogs.find(catalog);
    if (c == snap.catalogs.end() || !c->second.ok) {
        return std::nullopt;
    }
    const auto t = c->second.tracks.find(rel);
    if (t == c->second.tracks.end()) {
        return std::nullopt;
    }
    return joined(field == Field::Rating ? t->second.ratings : t->second.comments);
}

// Run state -------------------------------------------------------------

struct Failure
{
    int rule = 0;
    int step = -1;  // index into the steps, -1 for the setup
    std::string detail;
};

struct Pending
{
    std::string catalog;
    std::string rel;
    Field field = Field::Rating;
    std::string expected;
};

// An outside change Sync has not taken over yet: what a look may propose.
struct Exemption
{
    std::string catalog;  // "engine" for a player change, "rekordbox" for rekordbox's
    std::string file;     // lowercase file name
    Field field = Field::Rating;
};

// A playlist as a change outside Seabass left it, in one catalog: its
// members in order, or nullopt where it was deleted or renamed away.
struct ListPending
{
    std::string catalog;
    std::string path;
    std::optional<std::vector<std::string>> members;
    std::string followsRename;  // rekordbox's new name, which Sync may give it
    // The player put tracks it already had in a new order, and no Sync
    // has written since.
    bool reordered = false;
};

// An outside playlist change Sync has not taken over yet, by the
// playlist's rekordbox id (what the plan's playlist:, member: and order:
// keys name).
struct ListExemption
{
    std::string catalog;  // "engine" for a player change, "rekordbox" for rekordbox's
    std::uint32_t id = 0;
    bool nameOnly = false;  // a rename: only the playlist: key is its change
};

std::optional<std::vector<std::string>> listState(const Snapshot &snap, const std::string &catalog,
                                                  const std::string &path)
{
    const auto c = snap.catalogs.find(catalog);
    if (c == snap.catalogs.end()) {
        return std::nullopt;
    }
    const auto list = c->second.playlists.find(path);
    if (list == c->second.playlists.end()) {
        return std::nullopt;
    }
    return list->second;
}

std::string membersText(const std::optional<std::vector<std::string>> &members)
{
    if (!members) {
        return "(no playlist)";
    }
    // In playlist order: joined() sorts, which hides a reorder.
    std::string text;
    for (const auto &member : *members) {
        text += (text.empty() ? "" : "|") + member;
    }
    return "[" + text + "]";
}

struct ReplayResult
{
    std::optional<Failure> failure;
    std::vector<int> did = std::vector<int>(KindCount, 0);
    // Saves that changed the order the player gave a playlist since the
    // last Sync (#468): counted, not failed, until that is decided.
    int overPlayerOrder = 0;
};

// Whether the tracks two states of a playlist share stand in another
// order in one than in the other.
bool sharedOrderDiffers(const std::optional<std::vector<std::string>> &a,
                        const std::optional<std::vector<std::string>> &b)
{
    if (!a || !b) {
        return false;
    }
    const std::set<std::string> inA(a->begin(), a->end());
    const std::set<std::string> inB(b->begin(), b->end());
    std::vector<std::string> x;
    std::vector<std::string> y;
    std::copy_if(a->begin(), a->end(), std::back_inserter(x), [&](const std::string &m) { return inB.contains(m); });
    std::copy_if(b->begin(), b->end(), std::back_inserter(y), [&](const std::string &m) { return inA.contains(m); });
    return x != y;
}

bool isRekordboxReason(EngineUpdateReason reason)
{
    return reason == EngineUpdateReason::RekordboxAdded || reason == EngineUpdateReason::RekordboxRemoved
        || reason == EngineUpdateReason::RekordboxRenamed || reason == EngineUpdateReason::RekordboxMoved
        || reason == EngineUpdateReason::RekordboxChanged || reason == EngineUpdateReason::ExportDropped;
}

bool proposing(const Row &row)
{
    return row.section == Section::Conflicts || RekordboxExportSyncListModel::writable(row.section);
}

bool ticked(const Row &row)
{
    return row.included && RekordboxExportSyncListModel::writable(row.section);
}

std::string rowKey(const Row &row)
{
    return RekordboxExportSyncListModel::sectionName(row.section).toStdString() + "|" + row.kind.toStdString() + "|"
        + row.header.key + "|" + (ticked(row) ? "ticked" : "unticked");
}

// What is asked in a question's row: one key a question. A row that stands for
// many goes by the name of Engine's playlist they are in, which a step may
// change, and is no new question for that.
std::vector<std::string> questionsOf(const Row &row)
{
    std::vector<std::string> keys;
    for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
        keys.push_back(conflict->header.key);
    }
    return keys;
}

// The row's key with its reason, ticked or not.
std::string reasonKey(const Row &row)
{
    return row.kind.toStdString() + "|" + row.header.key + "|" + std::to_string(static_cast<int>(row.header.reason));
}

std::vector<std::string> keysOf(const Row &row)
{
    std::vector<std::string> keys = {row.header.key};
    for (const auto &item : row.header.cueItems) {
        keys.push_back(item.key);
    }
    return keys;
}

struct KeyFile
{
    domain::ItemKey::Kind kind;
    std::string file;
};

std::optional<KeyFile> keyFile(const std::string &key)
{
    const auto parsed = domain::parseItemKey(key);
    if (!parsed || parsed->pathKey.empty()) {
        return std::nullopt;
    }
    return KeyFile{parsed->kind, fileNameLower(parsed->pathKey)};
}

// The rekordbox playlist id a playlist:, member: or order: key names.
std::optional<std::uint32_t> listKeyId(const std::string &key)
{
    const auto parsed = domain::parseItemKey(key);
    if (!parsed
        || (parsed->kind != domain::ItemKey::Kind::Playlist && parsed->kind != domain::ItemKey::Kind::Member
            && parsed->kind != domain::ItemKey::Kind::Order)) {
        return std::nullopt;
    }
    return parsed->playlistId;
}

bool under(const fs::path &path, const fs::path &root)
{
    std::error_code ec;
    const std::string p = genericUtf8(fs::weakly_canonical(path, ec));
    const std::string r = genericUtf8(fs::weakly_canonical(root, ec));
    return !r.empty() && p.size() > r.size() && p.compare(0, r.size(), r) == 0 && p[r.size()] == '/';
}

class Replay
{
public:
    Replay(fs::path fixture, fs::path scratch, int number, bool verbose)
        : m_fixture(std::move(fixture))
        , m_scratch(std::move(scratch))
        , m_number(number)
        , m_verbose(verbose)
    {
    }

    ~Replay() { tearDown(); }

    ReplayResult run(const std::vector<Step> &steps)
    {
        ReplayResult result;
        if (auto failure = setUp()) {
            result.failure = failure;
            return result;
        }
        for (std::size_t i = 0; i < steps.size(); ++i) {
            m_index = static_cast<int>(i);
            m_note.clear();
            bool did = false;
            auto failure = runStep(steps[i], &did);
            if (m_verbose) {
                std::cout << "  step " << (i + 1) << " " << stepText(steps[i]) << ": " << (did ? "did" : "no-op")
                          << (m_note.empty() ? "" : " (" + m_note + ")") << "\n";
            }
            if (failure) {
                result.failure = failure;
                return result;
            }
            if (did) {
                ++result.did[static_cast<int>(steps[i].kind)];
            }
        }
        result.overPlayerOrder = m_overPlayerOrder;
        return result;
    }

private:
    Failure fail(int rule, const std::string &detail) const { return Failure{rule, m_index, detail}; }

    // Setup ---------------------------------------------------------------

    std::optional<Failure> setUp()
    {
        m_index = -1;
        m_stick.paths = testing::makeEngineChangeStick(m_fixture, "monkey_test/stick-" + std::to_string(m_number));
        if (fs::exists(m_stick.paths.pioneer / "rekordbox" / "export.pdb")) {
            m_stick.catalogs.push_back("rekordbox");
            m_stick.libraries << QStringLiteral("rekordbox");
        }
        if (fs::exists(m_stick.paths.pioneer / "rekordbox" / "exportLibrary.db")) {
            m_stick.catalogs.push_back("onelibrary");
            m_stick.libraries << QStringLiteral("onelibrary");
        }
        m_stick.catalogs.push_back("engine");
        m_stick.libraries << QStringLiteral("engine");
        if (m_stick.catalogs.front() != "rekordbox") {
            return fail(0, "the fixture has no export.pdb");
        }
        m_probe = m_stick.paths.root.parent_path() / ("probe-" + std::to_string(m_number));
        m_open = true;
        openSession();
        if (auto failure = checkPaths()) {
            return failure;
        }

        // Bring the stick level the way a person would: Sync with the
        // default ticks, then remember the export.
        for (int round = 0; round < 3; ++round) {
            if (auto failure = analyze(*m_controller, "setup")) {
                return failure;
            }
            if (!m_controller->canStage()) {
                break;
            }
            m_controller->stageSelected();
            if (m_session->pendingCount() == 0) {
                break;
            }
            QVariantMap summary;
            if (auto failure = saveSession(&summary)) {
                return failure;
            }
            if (m_session->dirty()) {
                m_session->discard();
            }
        }
        if (auto failure = analyze(*m_controller, "setup")) {
            return failure;
        }
        if (m_controller->canRememberExport()) {
            QVariantMap summary;
            if (auto failure = rememberExport(&summary)) {
                return failure;
            }
            if (auto failure = analyze(*m_controller, "setup")) {
                return failure;
            }
        }
        for (const Row &row : m_controller->rows()->rows()) {
            m_setupReasons.insert(reasonKey(row));
            if (proposing(row)) {
                m_residue.insert(rowKey(row));
                for (auto &key : questionsOf(row)) {
                    m_asked.insert(std::move(key));
                }
                if (ticked(row)) {
                    m_residueTickedKeys.insert(row.header.key);
                }
            }
        }
        m_last = takeSnapshot(m_stick, m_probe);
        m_structure = structureViolations(m_last);
        m_dangling = m_last.engineDangling;
        if (m_verbose) {
            std::cout << "  setup: " << m_residue.size() << " rows Sync still proposes, "
                      << m_structure.size() << " structure notes at the start\n";
            for (const auto &note : m_structure) {
                std::cout << "    " << note << "\n";
            }
        }
        return std::nullopt;
    }

    void openSession()
    {
        auto *registry = EditSessionRegistry::instance();
        m_libraryId = registry->libraryIdForPath(m_stick.paths.pioneerPath());
        m_session =
            registry->openSession(m_libraryId, StickLabel, m_stick.paths.pioneerPath(), m_stick.paths.enginePath());
        m_session->setLibraryPaths(m_stick.paths.pioneerPath(), m_stick.paths.enginePath());
        m_controller = std::make_unique<RekordboxExportSyncController>();
    }

    // The controller holds a plain pointer to the session: gone first.
    void closeSession()
    {
        m_controller.reset();
        if (m_session && m_session->dirty()) {
            m_session->discard();
        }
        EditSessionRegistry::instance()->closeSession(m_libraryId);
        m_session = nullptr;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }

    void tearDown()
    {
        if (!m_open) {
            return;
        }
        m_open = false;
        if (m_session) {
            seabass::tests::waitUntil([&] { return !m_session->writing(); }, WaitMs);
        }
        if (m_controller) {
            seabass::tests::waitUntil([&] { return !m_controller->busy(); }, WaitMs);
        }
        closeSession();
        LibraryCatalogCache::instance().waitUntilPrefetchIdle();
        LibraryCatalogCache::instance().waitUntilRefreshesIdle();
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_stick.paths.root));
        std::error_code ec;
        fs::remove_all(m_stick.paths.root, ec);
        fs::remove_all(m_probe, ec);
    }

    std::optional<Failure> checkPaths() const
    {
        const fs::path scratch = testing::scratchRoot();
        std::vector<std::pair<std::string, fs::path>> places = {
            {"stick", m_stick.paths.root},
            {"rekordbox path", pathFromUtf8(m_session->rekordboxPath().toStdString())},
            {"Engine path", pathFromUtf8(m_session->enginePath().toStdString())},
        };
        for (const auto &[what, place] : places) {
            if (!under(place, scratch)) {
                return fail(0, "the " + what + " " + pathToUtf8(place) + " is not under the scratch folder");
            }
        }
        // ctest gives every test a home of its own ("test-home"); run by
        // hand, sandboxSeabassHome put it under scratch.
        const QByteArray homeEnv = qgetenv("SEABASS_HOME");
        const fs::path home = pathFromUtf8(homeEnv.toStdString());
        const bool homeIsolated = !homeEnv.isEmpty()
            && (under(home, scratch) || home.lexically_normal().parent_path().filename() == "test-home");
        if (!homeIsolated) {
            return fail(0, "the Seabass home is not a test home: " + homeEnv.toStdString());
        }
        const std::string backups = m_session->stickBackupDir();
        if (!backups.empty() && !under(pathFromUtf8(backups), scratch) && !under(pathFromUtf8(backups), home)) {
            return fail(0, "backups would go to " + backups + ", outside scratch and the test home");
        }
        return std::nullopt;
    }

    // Waits -----------------------------------------------------------------

    bool waitIdle()
    {
        QCoreApplication::processEvents();
        return seabass::tests::waitUntil(
            [&] { return (!m_controller || !m_controller->busy()) && (!m_session || !m_session->writing()); }, WaitMs);
    }

    std::optional<Failure> analyze(RekordboxExportSyncController &controller, const char *when)
    {
        if (!seabass::tests::waitUntil([&] { return !controller.busy(); }, WaitMs)) {
            return fail(0, std::string("Sync was still busy before the ") + when + " look");
        }
        controller.analyze(StickLabel, m_stick.paths.pioneerPath(), m_stick.paths.enginePath());
        QCoreApplication::processEvents();
        if (!seabass::tests::waitUntil([&] { return !controller.busy(); }, WaitMs)) {
            return fail(0, std::string("the ") + when + " look did not finish");
        }
        if (!controller.analyzed() || !controller.errorMessage().isEmpty()) {
            return fail(5, std::string("the ") + when + " look could not read the stick: "
                               + controller.errorMessage().toStdString());
        }
        return std::nullopt;
    }

    std::optional<Failure> saveSession(QVariantMap *summary)
    {
        QSignalSpy finished(m_session, &LibraryEditSession::saveFinished);
        m_session->save();
        if (!seabass::tests::waitUntil([&] { return !finished.isEmpty(); }, WaitMs)) {
            return fail(0, "the save did not finish");
        }
        *summary = finished.takeFirst().at(0).toMap();
        if (!waitIdle()) {
            return fail(0, "Sync did not settle after the save");
        }
        return std::nullopt;
    }

    // Saved at once by the controller, or refused without a save.
    std::optional<Failure> rememberExport(QVariantMap *summary)
    {
        QSignalSpy finished(m_session, &LibraryEditSession::saveFinished);
        m_controller->rememberExport();
        QCoreApplication::processEvents();
        const bool started = !finished.isEmpty() || m_session->writing() || m_session->dirty();
        if (!started) {
            return std::nullopt;
        }
        if (!seabass::tests::waitUntil([&] { return !finished.isEmpty(); }, WaitMs)) {
            return fail(0, "remembering the export did not finish");
        }
        *summary = finished.takeFirst().at(0).toMap();
        if (!waitIdle()) {
            return fail(0, "Sync did not settle after remembering the export");
        }
        return std::nullopt;
    }

    // Steps -------------------------------------------------------------------

    std::optional<Failure> runStep(const Step &step, bool *did)
    {
        if (!waitIdle()) {
            return fail(0, "the stick did not settle before the step");
        }
        const Snapshot before = takeSnapshot(m_stick, m_probe);
        const auto drift = diffSnapshots(m_last, before);
        if (!drift.empty() || before.engineDangling != m_last.engineDangling) {
            Failure failure =
                fail(1, "a catalog changed after the previous step had ended: "
                            + (drift.empty() ? std::string("Engine entries") : diffText(drift.front())));
            failure.step = std::max(0, m_index - 1);
            return failure;
        }

        m_allowed = {};
        m_promise = {};
        std::optional<Failure> failure;
        switch (step.kind) {
        case Kind::Add:
        case Kind::Remove:
        case Kind::Move:
        case Kind::Rename:
        case Kind::Create:
        case Kind::Delete:
            failure = playlistStep(step, before, did);
            break;
        case Kind::Sync:
            failure = syncStep(did);
            break;
        case Kind::Player:
            failure = outsideStep(step, before, "engine", did);
            break;
        case Kind::Rekordbox:
            failure = outsideStep(step, before, "rekordbox", did);
            break;
        case Kind::PlayerList:
            failure = playerListStep(step, before, did);
            break;
        case Kind::RekordboxList:
            failure = rekordboxListStep(step, before, did);
            break;
        case Kind::Session:
            failure = sessionStep(did);
            break;
        case Kind::Look:
            failure = lookStep(did);
            break;
        case Kind::Clicks:
            failure = clicksStep(step, did);
            break;
        }
        if (failure) {
            return failure;
        }
        if (!waitIdle()) {
            return fail(0, "the stick did not settle after the step");
        }
        const Snapshot after = takeSnapshot(m_stick, m_probe);
        if (auto broken = checkStructure(after)) {
            return broken;
        }
        if (auto changed = checkTouched(step, before, after)) {
            return changed;
        }
        if (m_outsideLanded) {
            m_pending.push_back(*m_outsideLanded);
            m_exemptions.push_back(Exemption{m_outsideLanded->catalog, fileNameLower(m_outsideLanded->rel),
                                             m_outsideLanded->field});
            m_outsideLanded.reset();
        }
        if (step.kind == Kind::PlayerList || step.kind == Kind::RekordboxList) {
            if (*did) {
                std::set<std::pair<std::string, std::string>> reordered;
                for (const ListPending &p : m_listPending) {
                    if (p.reordered) {
                        reordered.insert({p.catalog, p.path});
                    }
                }
                std::erase_if(m_listPending, [&](const ListPending &p) {
                    return m_allowed.listCatalogs.contains(p.catalog) && m_allowed.playlists.contains(p.path);
                });
                for (const auto &catalog : m_allowed.listCatalogs) {
                    for (const auto &path : m_allowed.playlists) {
                        ListPending pending{catalog, path, listState(after, catalog, path)};
                        pending.reordered = reordered.contains({catalog, path})
                            || (catalog == "engine" && sharedOrderDiffers(listState(before, catalog, path), pending.members));
                        m_listPending.push_back(std::move(pending));
                    }
                }
                if (m_listLanded) {
                    m_listExemptions.push_back(*m_listLanded);
                }
                // Sync may carry rekordbox's rename over to the player's
                // playlist, and that keeps its members.
                if (m_rekordboxRename) {
                    m_renamedPaths[m_rekordboxRename->first] = m_rekordboxRename->second;
                }
                for (ListPending &p : m_listPending) {
                    if (p.catalog == "engine" && m_renamedPaths.contains(p.path)) {
                        p.followsRename = m_renamedPaths.at(p.path);
                    }
                }
            }
            m_listLanded.reset();
            m_rekordboxRename.reset();
        } else if (*did && !m_allowed.playlists.empty()) {
            // A Browse playlist save is Seabass's own: what it left is
            // what stays now.
            for (ListPending &p : m_listPending) {
                // Under rekordbox's new name once Sync carried it over.
                const bool renamed = !p.followsRename.empty() && m_allowed.playlists.contains(p.followsRename);
                const std::string &at = renamed ? p.followsRename : p.path;
                if (m_allowed.playlists.contains(at)) {
                    auto now = listState(after, p.catalog, at);
                    // The record still holds the order from before the
                    // player's reorder, so the save may take it for its
                    // own (#468). Counted and logged until that is decided.
                    if (p.reordered && sharedOrderDiffers(p.members, now)) {
                        ++m_overPlayerOrder;
                        p.reordered = false;
                        std::cout << "monkey: step " << (m_index + 1) << " saved over the order the player gave '" << at
                                  << "': " << membersText(p.members) << " became " << membersText(now) << "\n";
                    }
                    p.members = std::move(now);
                }
            }
        }
        if (auto overwritten = checkPending(after)) {
            return overwritten;
        }
        if (m_promise.kind && *did) {
            if (auto broken = checkPromise(before, after)) {
                return broken;
            }
        }
        m_last = after;
        return std::nullopt;
    }

    // The lists every catalog has, sorted, and the tracks every catalog
    // lists.
    std::vector<std::string> commonLists(const Snapshot &snap) const
    {
        std::vector<std::string> lists;
        const CatalogSnapshot &rb = snap.catalogs.at("rekordbox");
        for (const auto &list : rb.lists) {
            bool everywhere = true;
            for (const auto &[catalog, c] : snap.catalogs) {
                everywhere = everywhere && c.ok && c.lists.contains(list);
            }
            const auto titles = rb.titles.find(list);
            const bool slashInTitle = titles != rb.titles.end()
                && std::any_of(titles->second.begin(), titles->second.end(),
                               [](const std::string &t) { return t.find('/') != std::string::npos; });
            if (everywhere && !slashInTitle) {
                lists.push_back(list);
            }
        }
        return lists;
    }

    std::vector<std::string> commonTracks(const Snapshot &snap) const
    {
        std::vector<std::string> rels;
        for (const auto &[rel, facts] : snap.catalogs.at("rekordbox").tracks) {
            if (facts.filePath.empty()) {
                continue;
            }
            bool everywhere = true;
            for (const auto &[catalog, c] : snap.catalogs) {
                everywhere = everywhere && c.ok && c.tracks.contains(rel);
            }
            if (everywhere) {
                rels.push_back(rel);
            }
        }
        return rels;
    }

    bool nodeAnywhere(const Snapshot &snap, const std::string &path) const
    {
        return std::any_of(snap.catalogs.begin(), snap.catalogs.end(),
                           [&](const auto &entry) { return entry.second.nodes.contains(path); });
    }

    // A playlist's tracks as Browse shows them, and as places count them:
    // one listed twice by its first entry alone.
    static std::vector<std::string> onceEach(const std::vector<std::string> &entries)
    {
        std::vector<std::string> once;
        for (const std::string &entry : entries) {
            if (std::find(once.begin(), once.end(), entry) == once.end()) {
                once.push_back(entry);
            }
        }
        return once;
    }

    struct Promise
    {
        std::optional<Kind> kind;
        std::string playlist;
        std::string renamedTo;
        std::string rel;
        int toIndex = 0;
    };

    struct Allowed
    {
        // Playlist steps: these playlists' members and nodes may change.
        std::set<std::string> playlists;
        // Outside steps: this one value.
        std::optional<std::tuple<std::string, std::string, Field>> value;
        // Sync: these files (lowercase names) in Engine, and in the
        // rekordbox libraries only the ones written back.
        std::set<std::string> engineFiles;
        std::set<std::string> rekordboxFiles;
        bool sync = false;
        // Outside playlist steps: m_allowed.playlists, in these catalogs.
        std::set<std::string> listCatalogs;
    };

    std::optional<Failure> playlistStep(const Step &step, const Snapshot &before, bool *did)
    {
        const auto lists = commonLists(before);
        const auto tracks = commonTracks(before);
        const CatalogSnapshot &rb = before.catalogs.at("rekordbox");
        const QString pioneer = m_stick.paths.pioneerPath();
        const QString engine = m_stick.paths.enginePath();
        std::unique_ptr<PendingChange> change;
        Promise promise;
        promise.kind = step.kind;

        if (step.kind == Kind::Create) {
            const std::string name = "Monkey n" + std::to_string(step.c);
            if (nodeAnywhere(before, name)) {
                m_note = "the name is taken";
                return std::nullopt;
            }
            promise.playlist = name;
            change = std::make_unique<gui::CreatePlaylistChange>(pioneer, engine, name, m_stick.libraries);
        } else {
            if (lists.empty()) {
                m_note = "no playlist every library has";
                return std::nullopt;
            }
            const std::string list = lists[step.a % lists.size()];
            promise.playlist = list;
            const std::vector<std::string> &entries = rb.playlists.at(list);
            switch (step.kind) {
            case Kind::Add: {
                std::vector<std::string> candidates;
                for (const auto &rel : tracks) {
                    if (std::find(entries.begin(), entries.end(), rel) == entries.end()) {
                        candidates.push_back(rel);
                    }
                }
                if (candidates.empty()) {
                    m_note = "every track is in it";
                    return std::nullopt;
                }
                promise.rel = candidates[step.b % candidates.size()];
                const TrackFacts &facts = rb.tracks.at(promise.rel);
                auto edit = std::make_unique<gui::AddToPlaylistChange>(pioneer, engine, list, facts.filePath,
                                                                       QString::fromStdString(facts.title),
                                                                       m_stick.libraries);
                if (shownAsBrowse()) {
                    edit->shownIn(QStringLiteral("rekordbox"));
                }
                change = std::move(edit);
                break;
            }
            case Kind::Remove: {
                if (entries.empty() || !rb.tracks.contains(entries[step.b % entries.size()])) {
                    m_note = "nothing to remove";
                    return std::nullopt;
                }
                promise.rel = entries[step.b % entries.size()];
                const TrackFacts &facts = rb.tracks.at(promise.rel);
                auto edit = std::make_unique<gui::RemoveFromPlaylistChange>(pioneer, engine, list, facts.filePath,
                                                                            QString::fromStdString(facts.title),
                                                                            m_stick.libraries);
                if (shownAsBrowse()) {
                    edit->shownIn(QStringLiteral("rekordbox"));
                }
                change = std::move(edit);
                break;
            }
            case Kind::Move: {
                const std::vector<std::string> shown = onceEach(entries);
                const int n = static_cast<int>(shown.size());
                if (n < 2) {
                    m_note = "too short to move in";
                    return std::nullopt;
                }
                const int from = static_cast<int>(step.b % n);
                promise.rel = shown[from];
                if (std::count(entries.begin(), entries.end(), promise.rel) != 1 || !rb.tracks.contains(promise.rel)) {
                    m_note = "the track is in it twice";
                    return std::nullopt;
                }
                promise.toIndex = static_cast<int>(step.c % n);
                if (promise.toIndex == from) {
                    promise.toIndex = (from + 1) % n;
                }
                const TrackFacts &facts = rb.tracks.at(promise.rel);
                auto move = std::make_unique<gui::MoveInPlaylistChange>(pioneer, engine, list, facts.filePath,
                                                                        QString::fromStdString(facts.title),
                                                                        promise.toIndex, m_stick.libraries);
                if (shownAsBrowse()) {
                    move->shownIn(QStringLiteral("rekordbox"));
                }
                change = std::move(move);
                break;
            }
            case Kind::Rename: {
                const std::string newName = "Monkey r" + std::to_string(step.c);
                const auto slash = list.rfind('/');
                const std::string renamed = slash == std::string::npos ? newName : list.substr(0, slash + 1) + newName;
                if (nodeAnywhere(before, renamed)) {
                    m_note = "the name is taken";
                    return std::nullopt;
                }
                promise.renamedTo = renamed;
                const auto titles = rb.titles.find(list);
                change = std::make_unique<gui::RenamePlaylistChange>(
                    pioneer, engine, list, newName, m_stick.libraries,
                    titles == rb.titles.end() ? std::vector<std::string>{} : titles->second);
                break;
            }
            case Kind::Delete: {
                if (lists.size() < 3) {
                    m_note = "too few playlists left to delete one";
                    return std::nullopt;
                }
                change = std::make_unique<gui::DeletePlaylistChange>(pioneer, engine, list, m_stick.libraries);
                break;
            }
            default:
                return fail(0, "not a playlist step");
            }
        }

        m_allowed.playlists = {promise.playlist};
        if (!promise.renamedTo.empty()) {
            m_allowed.playlists.insert(promise.renamedTo);
        }
        m_note = "'" + promise.playlist + "'" + (promise.rel.empty() ? "" : " " + promise.rel);
        if (!m_session->stage(std::move(change), false)) {
            m_note += ", refused";
            return std::nullopt;
        }
        QVariantMap summary;
        if (auto failure = saveSession(&summary)) {
            return failure;
        }
        if (m_session->dirty()) {
            m_session->discard();
        }
        const QString error = summary.value(QStringLiteral("error")).toString();
        *did = error.isEmpty() && summary.value(QStringLiteral("written")).toInt() > 0;
        if (!error.isEmpty()) {
            m_note += ", save said: " + error.toStdString();
        }
        m_promise = promise;
        // The page looked again after the save: right after a Seabass save
        // it proposes nothing new.
        return checkLook(*m_controller, "after the playlist save", {});
    }

    std::optional<Failure> syncStep(bool *did)
    {
        if (auto failure = analyze(*m_controller, "sync")) {
            return failure;
        }
        if (auto failure = checkLook(*m_controller, "Sync", {})) {
            return failure;
        }
        m_allowed.sync = true;
        if (m_controller->canStage()) {
            m_controller->stageSelected();
            std::set<std::string> stagedKeys;
            for (const Row &row : m_controller->rows()->rows()) {
                if (!(row.staged || ticked(row))) {
                    continue;
                }
                for (const auto &key : keysOf(row)) {
                    stagedKeys.insert(key);
                    if (const auto file = keyFile(key)) {
                        m_allowed.engineFiles.insert(file->file);
                        if (row.section == Section::RestoresToRekordbox) {
                            m_allowed.rekordboxFiles.insert(file->file);
                        }
                    }
                }
            }
            if (m_session->pendingCount() == 0) {
                m_note = "nothing staged";
                return std::nullopt;
            }
            QVariantMap summary;
            if (auto failure = saveSession(&summary)) {
                return failure;
            }
            if (m_session->dirty()) {
                m_session->discard();
            }
            const QString error = summary.value(QStringLiteral("error")).toString();
            const int written = summary.value(QStringLiteral("written")).toInt();
            *did = error.isEmpty() && written > 0;
            m_note = std::to_string(stagedKeys.size()) + " keys staged, " + std::to_string(written) + " written";
            if (!error.isEmpty()) {
                m_note += ", save said: " + error.toStdString();
            }
            // What Sync wrote is no longer an outside change waiting.
            if (*did) {
                for (ListPending &p : m_listPending) {
                    p.reordered = false;
                }
            }
            for (const auto &key : stagedKeys) {
                if (const auto id = listKeyId(key)) {
                    std::erase_if(m_listExemptions, [&](const ListExemption &e) { return e.id == *id; });
                }
                const auto file = keyFile(key);
                if (!file) {
                    continue;
                }
                std::erase_if(m_exemptions, [&](const Exemption &e) {
                    return e.file == file->file
                        && ((e.field == Field::Rating && file->kind == domain::ItemKey::Kind::Rating)
                            || (e.field == Field::Comment && file->kind == domain::ItemKey::Kind::Comment));
                });
            }
            const bool clean = *did && summary.value(QStringLiteral("skipped")).toInt() == 0;
            return checkLook(*m_controller, "after the sync save", clean ? stagedKeys : std::set<std::string>{});
        }
        if (m_controller->canRememberExport()) {
            QVariantMap summary;
            if (auto failure = rememberExport(&summary)) {
                return failure;
            }
            *did = summary.value(QStringLiteral("error")).toString().isEmpty()
                && summary.value(QStringLiteral("written")).toInt() > 0;
            m_note = "remembered the export";
            return checkLook(*m_controller, "after remembering the export", {});
        }
        m_note = "nothing to do";
        return std::nullopt;
    }

    std::optional<Failure> outsideStep(const Step &step, const Snapshot &before, const std::string &catalog,
                                       bool *did)
    {
        const auto tracks = commonTracks(before);
        if (tracks.empty()) {
            m_note = "no track every library lists";
            return std::nullopt;
        }
        const std::string rel = tracks[step.a % tracks.size()];
        const TrackFacts &facts = before.catalogs.at(catalog).tracks.at(rel);
        const Field field = step.b % 2 == 0 ? Field::Rating : Field::Comment;
        const auto current = domain::effectiveRating(
            facts.ratings.front() == "none" ? std::optional<int>{} : std::optional<int>{std::stoi(facts.ratings.front())});
        int stars = 1 + static_cast<int>(step.c % 5);
        if (current && *current == stars) {
            stars = stars % 5 + 1;
        }
        std::string comment = (catalog == "engine" ? "monkey p" : "monkey r") + std::to_string(step.c);
        if (facts.comments.front() == comment) {
            comment += "x";
        }
        m_note = catalog + " " + fieldName(field) + " of " + rel;
        m_allowed.value = std::make_tuple(catalog, rel, field);

        LibraryCatalogCache::instance().waitUntilPrefetchIdle();
        LibraryCatalogCache::instance().waitUntilRefreshesIdle();
        try {
            if (catalog == "engine") {
                seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(m_stick.paths.engineUtf8());
                if (field == Field::Rating) {
                    writer.writeRating(facts.sourceId, stars);
                } else {
                    writer.writeAnnotation(facts.sourceId, std::nullopt, comment);
                }
            } else {
                seabass::infrastructure::rekordbox::PdbRowWriter rows(
                    pathToUtf8(m_stick.paths.pioneer / "rekordbox" / "export.pdb"));
                const auto id = static_cast<std::uint32_t>(std::stoul(facts.sourceId));
                std::string refusal;
                const bool set = field == Field::Rating ? rows.setTrackRating(id, stars)
                                                        : rows.setTrackComment(id, comment, &refusal);
                if (!set) {
                    m_note += ", the writer refused" + (refusal.empty() ? std::string() : ": " + refusal);
                } else if (!rows.commit()) {
                    m_note += ", not committed: " + rows.commitRefusal();
                }
            }
        } catch (const std::exception &e) {
            m_note += std::string(", the writer threw: ") + e.what();
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_stick.paths.root));

        // What it reads now is what must stay until something else
        // outside changes it.
        const Snapshot now = takeSnapshot(m_stick, m_probe);
        const auto was = valueOf(before, catalog, rel, field);
        const auto is = valueOf(now, catalog, rel, field);
        if (is && is != was) {
            *did = true;
            std::erase_if(m_pending, [&](const Pending &p) {
                return p.catalog == catalog && p.rel == rel && p.field == field;
            });
            m_outsideLanded = Pending{catalog, rel, field, *is};
        }
        return std::nullopt;
    }

    // The rekordbox playlist these titles name in export.pdb, found level
    // by level; nullopt when none or more than one does.
    std::optional<std::uint32_t> rekordboxPlaylistId(const std::vector<std::string> &titles) const
    {
        try {
            const seabass::infrastructure::rekordbox::PdbRowWriter rows(
                pathToUtf8(m_stick.paths.pioneer / "rekordbox" / "export.pdb"));
            const auto tree = rows.playlistTree();
            std::uint32_t parent = 0;
            std::optional<std::uint32_t> found;
            for (const auto &title : titles) {
                found.reset();
                int matches = 0;
                for (const auto &node : tree) {
                    if (node.parentId == parent && node.name == title) {
                        found = node.id;
                        ++matches;
                    }
                }
                if (matches != 1) {
                    return std::nullopt;
                }
                parent = *found;
            }
            return found;
        } catch (const std::exception &) {
            return std::nullopt;
        }
    }

    // Playlists of one catalog an outside step may pick: no children, no
    // "/" in a title, a name no other node spells.
    static std::vector<std::string> plainLists(const CatalogSnapshot &c)
    {
        std::vector<std::string> lists;
        for (const auto &list : c.lists) {
            const auto titles = c.titles.find(list);
            if (titles == c.titles.end() || titles->second.empty()
                || std::any_of(titles->second.begin(), titles->second.end(),
                               [](const std::string &t) { return t.find('/') != std::string::npos; })) {
                continue;
            }
            const auto child = c.nodes.lower_bound(list + "/");
            if (child != c.nodes.end() && child->compare(0, list.size() + 1, list + "/") == 0) {
                continue;
            }
            lists.push_back(list);
        }
        return lists;
    }

    static std::string renamedPath(const std::string &path, const std::string &newTitle)
    {
        const auto slash = path.rfind('/');
        return slash == std::string::npos ? newTitle : path.substr(0, slash + 1) + newTitle;
    }

    // A playlist change on the player, written to Engine's database the
    // way Engine DJ would (Seabass's own playlist writers, by id).
    std::optional<Failure> playerListStep(const Step &step, const Snapshot &before, bool *did)
    {
        namespace engine = seabass::infrastructure::engine;
        const CatalogSnapshot &en = before.catalogs.at("engine");
        const std::string root = m_stick.paths.engineUtf8();
        const auto lists = plainLists(en);
        const int op = static_cast<int>(step.b % 6);
        const char *const opNames[] = {"create", "rename", "delete", "reorder", "add to", "take out of"};
        m_allowed.listCatalogs = {"engine"};
        std::string path;
        std::vector<std::string> titles;
        if (op == 0) {
            path = "Monkey p" + std::to_string(step.c);
            titles = {path};
            if (nodeAnywhere(before, path)) {
                m_note = "player create: the name is taken";
                return std::nullopt;
            }
        } else {
            if (lists.empty()) {
                m_note = "player: no playlist to change";
                return std::nullopt;
            }
            path = lists[step.a % lists.size()];
            titles = en.titles.at(path);
        }
        m_allowed.playlists = {path};
        auto rbId = op == 0 ? std::nullopt : rekordboxPlaylistId(titles);
        if (op != 0 && !rbId && m_renamedInRekordbox.contains(titles)) {
            // rekordbox renamed it and Sync has not carried that over yet.
            rbId = m_renamedInRekordbox.at(titles);
        }
        m_note = std::string("player ") + opNames[op] + " '" + path + "'";

        LibraryCatalogCache::instance().waitUntilPrefetchIdle();
        LibraryCatalogCache::instance().waitUntilRefreshesIdle();
        try {
            if (op == 0) {
                engine::createEnginePlaylist(root, titles);
            } else {
                const std::int64_t id = engine::resolveEnginePlaylistId(root, titles);
                const std::vector<std::string> &members = en.playlists.at(path);
                switch (op) {
                case 1: {
                    std::vector<std::string> to = titles;
                    to.back() += " p" + std::to_string(step.c);
                    const std::string renamed = renamedPath(path, to.back());
                    if (nodeAnywhere(before, renamed)) {
                        m_note += ", the new name is taken";
                        break;
                    }
                    m_allowed.playlists.insert(renamed);
                    m_note += " to '" + renamed + "'";
                    engine::renameEnginePlaylistById(root, id, to);
                    break;
                }
                case 2:
                    if (lists.size() < 3) {
                        m_note += ", too few playlists left";
                        break;
                    }
                    engine::deleteEnginePlaylistById(root, id);
                    break;
                case 3: {
                    auto order = engine::engineTrackIdsInPlaylistById(root, id);
                    const std::set<std::int64_t> once(order.begin(), order.end());
                    if (order.size() < 2 || once.size() != order.size()) {
                        m_note += ", too short or a track twice";
                        break;
                    }
                    std::rotate(order.begin(), order.begin() + 1 + static_cast<long>(step.c % (order.size() - 1)),
                                order.end());
                    engine::reorderEnginePlaylistById(root, id, order);
                    break;
                }
                case 4: {
                    std::vector<std::string> candidates;
                    for (const auto &[rel, facts] : en.tracks) {
                        if (!facts.filePath.empty() && std::find(members.begin(), members.end(), rel) == members.end()) {
                            candidates.push_back(rel);
                        }
                    }
                    if (candidates.empty()) {
                        m_note += ", every track is in it";
                        break;
                    }
                    const std::string rel = candidates[step.c % candidates.size()];
                    m_note += " " + rel;
                    engine::addToEnginePlaylistById(root, id, std::stoll(en.tracks.at(rel).sourceId));
                    break;
                }
                case 5: {
                    if (members.empty() || !en.tracks.contains(members[step.c % members.size()])) {
                        m_note += ", nothing to take out";
                        break;
                    }
                    const std::string rel = members[step.c % members.size()];
                    m_note += " " + rel;
                    engine::removeFromEnginePlaylistById(root, id, std::stoll(en.tracks.at(rel).sourceId));
                    break;
                }
                default:
                    break;
                }
            }
        } catch (const std::exception &e) {
            m_note += std::string(", the writer threw: ") + e.what();
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_stick.paths.root));
        return landedList(before, "engine", rbId, did);
    }

    // rekordbox renames a playlist and exports again: export.pdb with a
    // raised sequence, and exportLibrary.db where the stick has one.
    std::optional<Failure> rekordboxListStep(const Step &step, const Snapshot &before, bool *did)
    {
        const CatalogSnapshot &rb = before.catalogs.at("rekordbox");
        const auto lists = plainLists(rb);
        if (lists.empty()) {
            m_note = "rekordbox: no playlist to rename";
            return std::nullopt;
        }
        const std::string path = lists[step.a % lists.size()];
        const std::vector<std::string> titles = rb.titles.at(path);
        const std::string newTitle = titles.back() + " r" + std::to_string(step.c);
        const std::string renamed = renamedPath(path, newTitle);
        m_note = "rekordbox rename '" + path + "' to '" + renamed + "'";
        if (nodeAnywhere(before, renamed)) {
            m_note += ", the new name is taken";
            return std::nullopt;
        }
        const auto id = rekordboxPlaylistId(titles);
        if (!id) {
            m_note += ", export.pdb does not name it once";
            return std::nullopt;
        }
        m_allowed.playlists = {path, renamed};
        m_rekordboxRename = {path, renamed};
        m_renamedInRekordbox[titles] = *id;
        for (const auto &catalog : m_stick.catalogs) {
            if (catalog != "engine") {
                m_allowed.listCatalogs.insert(catalog);
            }
        }

        LibraryCatalogCache::instance().waitUntilPrefetchIdle();
        LibraryCatalogCache::instance().waitUntilRefreshesIdle();
        try {
            seabass::infrastructure::rekordbox::PdbRowWriter rows(
                pathToUtf8(m_stick.paths.pioneer / "rekordbox" / "export.pdb"));
            if (!rows.renamePlaylist(*id, newTitle)) {
                m_note += ", export.pdb refused";
            } else if (!rows.commit()) {
                m_note += ", not committed: " + rows.commitRefusal();
            }
            if (m_allowed.listCatalogs.contains("onelibrary")) {
                seabass::infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(m_stick.paths.pioneer));
                one.renamePlaylist(*domain::PlaylistPath::of(titles), newTitle);
            }
        } catch (const std::exception &e) {
            m_note += std::string(", the writer threw: ") + e.what();
        }
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_stick.paths.root));
        return landedList(before, "rekordbox", id, did);
    }

    // Whether the outside playlist step changed what it may change, and
    // the rekordbox playlist a look may now propose something about.
    std::optional<Failure> landedList(const Snapshot &before, const std::string &side,
                                      std::optional<std::uint32_t> rekordboxId, bool *did)
    {
        const Snapshot now = takeSnapshot(m_stick, m_probe);
        for (const auto &catalog : m_allowed.listCatalogs) {
            for (const auto &path : m_allowed.playlists) {
                if (listState(before, catalog, path) != listState(now, catalog, path)) {
                    *did = true;
                }
            }
        }
        if (*did && rekordboxId) {
            m_listLanded = ListExemption{side, *rekordboxId, side == "rekordbox"};
        }
        return std::nullopt;
    }

    std::optional<Failure> sessionStep(bool *did)
    {
        closeSession();
        *did = !EditSessionRegistry::instance()->hasSession(m_libraryId);
        if (!*did) {
            m_note = "the old session stayed";
        }
        openSession();
        if (auto failure = analyze(*m_controller, "new session")) {
            return failure;
        }
        return checkLook(*m_controller, "in the new session", {});
    }

    std::optional<Failure> lookStep(bool *did)
    {
        RekordboxExportSyncController look;
        if (auto failure = analyze(look, "fresh")) {
            return failure;
        }
        *did = true;
        return checkLook(look, "a fresh look", {});
    }

    // What the page counts, marks and has staged, against each other. Empty
    // when they agree.
    std::string stagedAgainstTicked(RekordboxExportSyncController &page) const
    {
        const QStringList waiting = m_session->pendingDescriptions();
        int all = 0;
        for (const Row &row : page.rows()->rows()) {
            if (row.staged != ticked(row)) {
                return row.header.key + (row.staged ? " is staged and not ticked" : " is ticked and not staged");
            }
            if (row.staged && !waiting.contains(row.stagedDescription)) {
                return row.header.key + " is staged as '" + row.stagedDescription.toStdString()
                    + "', which no waiting change says";
            }
            all += ticked(row) ? 1 : 0;
        }
        if (page.checkedCount() != all || page.stagedCount() != all) {
            return std::to_string(all) + " rows are ticked, " + std::to_string(page.checkedCount()) + " counted, "
                + std::to_string(page.stagedCount()) + " staged";
        }
        if (page.canStage() != m_session->dirty()) {
            return page.canStage() ? "something is chosen and nothing waits" : "nothing is chosen and something waits";
        }
        return {};
    }

    // Clicks on the page as the app runs it. What waits when the step ends is
    // discarded, and a save among them is undone, so the stick is as it was.
    std::optional<Failure> clicksStep(const Step &step, bool *did)
    {
        if (m_session->dirty()) {
            m_note = "something waits already";
            return std::nullopt;
        }
        RekordboxExportSyncController::setStageByHandForTesting(false);
        std::optional<Failure> failure = clicks(step, did);
        if (!failure && !waitIdle()) {
            failure = fail(0, "the stick did not settle after the clicks");
        }
        RekordboxExportSyncController::setStageByHandForTesting(true);
        if (failure) {
            return failure;
        }
        // The step's own page, as the other steps know it.
        if (auto unread = analyze(*m_controller, "after the clicks")) {
            return unread;
        }
        return checkLook(*m_controller, "after the clicks", {});
    }

    std::optional<Failure> clicks(const Step &step, bool *did)
    {
        std::mt19937_64 rng(step.a);
        auto page = std::make_unique<RekordboxExportSyncController>();
        if (auto failure = analyze(*page, "clicked page's")) {
            return failure;
        }
        if (page->proposalEmpty()) {
            m_note = "nothing to click";
            return std::nullopt;
        }
        std::string done;
        const auto wrong = [&](const std::string &detail) { return fail(7, "after" + done + ": " + detail); };
        const auto pick = [&](const std::function<bool(const Row &)> &fits) {
            std::vector<int> at;
            const auto &rows = page->rows()->rows();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                if (fits(rows[i])) {
                    at.push_back(static_cast<int>(i));
                }
            }
            return at.empty() ? -1 : at[static_cast<std::size_t>(rng() % at.size())];
        };
        const auto idle = [&] {
            return seabass::tests::waitUntil([&] { return !page->busy() && !m_session->writing(); }, WaitMs)
                && waitIdle();
        };
        const auto answerable = [](const Row &row) {
            return row.section == Section::Conflicts && row.conflict && !row.conflict->rekordboxChoice.empty();
        };
        // Selected before the page was opened again: the first choice replaces it.
        bool fromBefore = false;
        bool saved = false;
        for (int click = 0; click < 14; ++click) {
            const auto what = rng() % 11;
            bool chose = true;
            if (what <= 2) {
                const int row = pick([](const Row &r) { return RekordboxExportSyncListModel::writable(r.section); });
                if (row < 0) {
                    continue;
                }
                const bool on = !page->rows()->rows()[static_cast<std::size_t>(row)].included;
                done += std::string(on ? " tick " : " untick ")
                    + page->rows()->rows()[static_cast<std::size_t>(row)].header.key;
                page->setIncluded(row, on);
            } else if (what == 3) {
                const int row = pick(answerable);
                if (row < 0) {
                    continue;
                }
                const bool rekordboxSide = rng() % 2 == 0;
                done += std::string(rekordboxSide ? " rekordbox's side of " : " Engine's side of ")
                    + page->rows()->rows()[static_cast<std::size_t>(row)].header.key;
                page->resolveConflict(row, rekordboxSide);
            } else if (what == 4) {
                const int row = pick([](const Row &r) {
                    return r.section == Section::Conflicts && !r.resolvedSide.isEmpty();
                });
                if (row < 0) {
                    continue;
                }
                done += " no answer to " + page->rows()->rows()[static_cast<std::size_t>(row)].header.key;
                page->clearConflictResolution(row);
            } else if (what == 5) {
                const int row = pick([](const Row &r) { return RekordboxExportSyncListModel::canKeepOut(r); });
                if (row < 0) {
                    continue;
                }
                const bool out = !page->rows()->rows()[static_cast<std::size_t>(row)].keptOut;
                done += std::string(out ? " leave out " : " offer again ")
                    + page->rows()->rows()[static_cast<std::size_t>(row)].header.key;
                page->setKeptOut(row, out);
            } else if (what == 6) {
                done += " all the safe ones";
                page->includeSafe();
            } else if (what == 7) {
                done += " none";
                page->selectNone();
            } else if (what == 8) {
                done += " show them";
                page->showKeptOut();
                chose = false;
            } else if (what == 9) {
                done += " open again";
                page.reset();
                page = std::make_unique<RekordboxExportSyncController>();
                if (auto failure = analyze(*page, "page opened again's")) {
                    return failure;
                }
                fromBefore = m_session->dirty();
                chose = false;
            } else {
                // One save a step, and back: a save takes its time.
                if (saved || !m_session->dirty()) {
                    continue;
                }
                saved = true;
                fromBefore = false;
                done += " save";
                QVariantMap summary;
                if (auto failure = saveSession(&summary)) {
                    return failure;
                }
                if (!idle()) {
                    return fail(0, "the page did not settle after its save");
                }
                const QString error = summary.value(QStringLiteral("error")).toString();
                if (error.isEmpty()) {
                    if (page->checkedCount() != 0 || m_session->dirty()) {
                        return wrong("the save landed and something is still ticked or waiting");
                    }
                    if (!m_session->canUndo()) {
                        return wrong("the save landed and cannot be undone");
                    }
                    done += " undo";
                    QSignalSpy undone(m_session, &LibraryEditSession::saveFinished);
                    page->undoLastOperation();
                    if (!seabass::tests::waitUntil([&] { return !undone.isEmpty(); }, WaitMs)) {
                        return fail(0, "the undo did not finish");
                    }
                    const QString refused = undone.first().at(0).toMap().value(QStringLiteral("error")).toString();
                    if (!refused.isEmpty()) {
                        return wrong("the undo said: " + refused.toStdString());
                    }
                } else {
                    done += " (which said: " + error.toStdString() + ")";
                }
                chose = false;
            }
            if (!idle()) {
                return fail(0, "the page did not settle after" + done);
            }
            if (!page->errorMessage().isEmpty() && chose) {
                return wrong("refused: " + page->errorMessage().toStdString());
            }
            fromBefore = fromBefore && !chose;
            if (fromBefore) {
                if (page->checkedCount() != 0 || !m_session->dirty() || page->statusMessage().isEmpty()) {
                    return wrong("what was selected before no longer waits, or the page does not say so");
                }
                continue;
            }
            // Staged once the event loop comes round, and not changed after.
            seabass::tests::waitUntil([&] { return stagedAgainstTicked(*page).empty(); }, 5000);
            QCoreApplication::processEvents();
            if (const std::string differs = stagedAgainstTicked(*page); !differs.empty()) {
                return wrong(differs);
            }
            *did = *did || m_session->dirty();
        }
        m_note = "clicked" + done;
        if (m_session->dirty()) {
            m_session->discard();
        }
        if (page->checkedCount() != 0 || page->stagedCount() != 0) {
            return wrong("discarded, and something is still ticked");
        }
        return std::nullopt;
    }

    // Rules ---------------------------------------------------------------

    // Rule 3. A row Sync proposes was there after the setup, or is about
    // an outside change not synced yet and blames the side that made it.
    // After a clean sync save, nothing it wrote comes back ticked.
    std::optional<Failure> checkLook(RekordboxExportSyncController &controller, const std::string &when,
                                     const std::set<std::string> &justWritten)
    {
        if (!controller.analyzed()) {
            return std::nullopt;
        }
        for (const Row &row : controller.rows()->rows()) {
            const std::string section = RekordboxExportSyncListModel::sectionName(row.section).toStdString();
            std::set<std::string> authors;
            for (const auto &key : keysOf(row)) {
                if (const auto id = listKeyId(key)) {
                    const auto parsed = domain::parseItemKey(key);
                    const bool playlistKey = parsed && parsed->kind == domain::ItemKey::Kind::Playlist;
                    for (const ListExemption &e : m_listExemptions) {
                        if (e.id == *id && (playlistKey || !e.nameOnly)) {
                            authors.insert(e.catalog);
                        }
                    }
                }
                const auto file = keyFile(key);
                if (!file) {
                    continue;
                }
                for (const Exemption &e : m_exemptions) {
                    const bool sameField = (e.field == Field::Rating && file->kind == domain::ItemKey::Kind::Rating)
                        || (e.field == Field::Comment && file->kind == domain::ItemKey::Kind::Comment);
                    if (sameField && e.file == file->file) {
                        authors.insert(e.catalog);
                    }
                }
            }
            const std::string where = when + ": " + section + " row " + row.kind.toStdString() + " " + row.header.key;
            // A playlist exemption covers every member key of that playlist,
            // so a reason the row already had at the setup is no blame.
            const bool sameAsSetup = m_setupReasons.contains(reasonKey(row));
            if (authors == std::set<std::string>{"rekordbox"} && row.header.reason == EngineUpdateReason::EngineOwn
                && !sameAsSetup) {
                return fail(3, where + " blames Engine for a rekordbox change");
            }
            if (!proposing(row)) {
                continue;
            }
            if (ticked(row) && justWritten.contains(row.header.key) && !m_residueTickedKeys.contains(row.header.key)) {
                return fail(3, where + " is proposed again right after Sync wrote it");
            }
            const std::vector<std::string> questions = questionsOf(row);
            if (m_residue.contains(rowKey(row))
                || (!questions.empty()
                    && std::all_of(questions.begin(), questions.end(), [&](const auto &key) { return m_asked.contains(key); }))) {
                continue;
            }
            if (authors.empty()) {
                return fail(3, where + " (" + row.header.reasonText + ") is proposed though nothing outside changed it");
            }
            if (authors == std::set<std::string>{"engine"} && isRekordboxReason(row.header.reason) && !sameAsSetup) {
                return fail(3, where + " blames rekordbox for a change made on the player");
            }
        }
        return std::nullopt;
    }

    std::optional<Failure> checkStructure(const Snapshot &after)
    {
        for (const auto &violation : structureViolations(after)) {
            if (!m_structure.contains(violation)) {
                return fail(5, violation);
            }
        }
        if (after.engineDangling > m_dangling) {
            return fail(5, "Engine entries pointing to a missing track went from " + std::to_string(m_dangling)
                               + " to " + std::to_string(after.engineDangling));
        }
        return std::nullopt;
    }

    // Rule 1.
    std::optional<Failure> checkTouched(const Step &step, const Snapshot &before, const Snapshot &after) const
    {
        const auto fileOf = [](const std::string &rel) { return fileNameLower(rel); };
        for (const Diff &diff : diffSnapshots(before, after)) {
            bool allowed = false;
            switch (step.kind) {
            case Kind::Add:
            case Kind::Remove:
            case Kind::Move:
            case Kind::Rename:
            case Kind::Create:
            case Kind::Delete:
                allowed = (diff.field == Field::Playlist || diff.field == Field::Node)
                    && m_allowed.playlists.contains(diff.subject);
                break;
            case Kind::PlayerList:
            case Kind::RekordboxList:
                allowed = (diff.field == Field::Playlist || diff.field == Field::Node)
                    && m_allowed.listCatalogs.contains(diff.catalog) && m_allowed.playlists.contains(diff.subject);
                break;
            case Kind::Player:
            case Kind::Rekordbox:
                allowed = m_allowed.value && std::get<0>(*m_allowed.value) == diff.catalog
                    && std::get<1>(*m_allowed.value) == diff.subject && std::get<2>(*m_allowed.value) == diff.field;
                break;
            case Kind::Sync:
                if (diff.catalog == "engine") {
                    // Engine's playlists are Sync's to write; not checked here.
                    allowed = diff.field == Field::Playlist || diff.field == Field::Node
                        || m_allowed.engineFiles.contains(fileOf(diff.subject));
                } else {
                    allowed = (diff.field == Field::Rating || diff.field == Field::Comment || diff.field == Field::Cues)
                        && m_allowed.rekordboxFiles.contains(fileOf(diff.subject));
                }
                break;
            case Kind::Session:
            case Kind::Look:
            case Kind::Clicks:  // what they save is undone again
                allowed = false;
                break;
            }
            if (!allowed) {
                return fail(1, "the step changed something it did not touch: " + diffText(diff));
            }
        }
        if (after.engineDangling != before.engineDangling && step.kind != Kind::Sync) {
            return fail(1, "Engine's playlist entries changed under a step that touches none");
        }
        return std::nullopt;
    }

    // Rule 2.
    std::optional<Failure> checkPending(const Snapshot &after) const
    {
        for (const Pending &p : m_pending) {
            const auto now = valueOf(after, p.catalog, p.rel, p.field);
            if (!now) {
                return fail(2, "the " + p.catalog + " track " + p.rel + " changed outside Seabass is gone");
            }
            if (*now != p.expected) {
                return fail(2, "the " + std::string(fieldName(p.field)) + " " + p.catalog + " was given outside Seabass on "
                                   + p.rel + " was overwritten: '" + p.expected + "' became '" + *now + "'");
            }
        }
        for (const ListPending &p : m_listPending) {
            auto now = listState(after, p.catalog, p.path);
            if (!now && !p.followsRename.empty()) {
                now = listState(after, p.catalog, p.followsRename);
            }
            if (now != p.members) {
                return fail(2, "the playlist '" + p.path + "' in " + p.catalog + ", as a change outside Seabass left it, "
                                   + "was overwritten: " + membersText(p.members) + " became " + membersText(now));
            }
        }
        return std::nullopt;
    }

    // Rule 6.
    std::optional<Failure> checkPromise(const Snapshot &before, const Snapshot &after) const
    {
        const Promise &p = m_promise;
        const auto count = [](const CatalogSnapshot &c, const std::string &list, const std::string &rel) {
            const auto found = c.playlists.find(list);
            return found == c.playlists.end() ? 0L : static_cast<long>(std::count(found->second.begin(),
                                                                                   found->second.end(), rel));
        };
        for (const auto &[catalog, c] : after.catalogs) {
            const CatalogSnapshot &was = before.catalogs.at(catalog);
            const std::string in = " in " + catalog;
            switch (*p.kind) {
            case Kind::Add:
                if (count(c, p.playlist, p.rel) == 0) {
                    return fail(6, "the added track is not in '" + p.playlist + "'" + in);
                }
                break;
            case Kind::Remove:
                if (count(was, p.playlist, p.rel) > 0 && count(c, p.playlist, p.rel) >= count(was, p.playlist, p.rel)) {
                    return fail(6, "the removed track is still in '" + p.playlist + "'" + in);
                }
                break;
            case Kind::Move: {
                const auto &rbBefore = before.catalogs.at("rekordbox").playlists.at(p.playlist);
                const auto listBefore = was.playlists.find(p.playlist);
                if (catalog != "rekordbox" && (listBefore == was.playlists.end() || listBefore->second != rbBefore)) {
                    break;  // a different order there to begin with
                }
                const auto list = c.playlists.find(p.playlist);
                const std::vector<std::string> shown =
                    list == c.playlists.end() ? std::vector<std::string>{} : onceEach(list->second);
                if (p.toIndex >= static_cast<int>(shown.size()) || shown[p.toIndex] != p.rel) {
                    return fail(6, "the moved track is not at place " + std::to_string(p.toIndex + 1) + " of '"
                                       + p.playlist + "'" + in);
                }
                break;
            }
            case Kind::Rename:
                if (!c.nodes.contains(p.renamedTo) || c.nodes.contains(p.playlist)) {
                    return fail(6, "'" + p.playlist + "' was not renamed to '" + p.renamedTo + "'" + in);
                }
                break;
            case Kind::Create:
                if (!c.nodes.contains(p.playlist)) {
                    return fail(6, "the new playlist '" + p.playlist + "' is missing" + in);
                }
                break;
            case Kind::Delete:
                if (c.nodes.contains(p.playlist)) {
                    return fail(6, "the deleted playlist '" + p.playlist + "' is still there" + in);
                }
                break;
            default:
                break;
            }
        }
        return std::nullopt;
    }

    fs::path m_fixture;
    fs::path m_scratch;
    int m_number = 0;
    bool m_verbose = false;
    bool m_open = false;
    Stick m_stick;
    fs::path m_probe;
    QString m_libraryId;
    LibraryEditSession *m_session = nullptr;
    std::unique_ptr<RekordboxExportSyncController> m_controller;
    int m_index = -1;
    std::string m_note;
    Snapshot m_last;
    std::set<std::string> m_structure;
    std::int64_t m_dangling = 0;
    std::set<std::string> m_residue;
    std::set<std::string> m_asked;  // the questions among them, each of a row for many
    std::set<std::string> m_residueTickedKeys;
    std::set<std::string> m_setupReasons;  // reasonKey of every row the setup look showed
    std::vector<Pending> m_pending;
    std::optional<Pending> m_outsideLanded;
    std::vector<Exemption> m_exemptions;
    std::vector<ListPending> m_listPending;
    int m_overPlayerOrder = 0;
    std::optional<std::pair<std::string, std::string>> m_rekordboxRename;  // this step's, from and to
    std::map<std::vector<std::string>, std::uint32_t> m_renamedInRekordbox;  // old titles, rekordbox id
    std::map<std::string, std::string> m_renamedPaths;  // rekordbox renames: old path, new path
    std::optional<ListExemption> m_listLanded;
    std::vector<ListExemption> m_listExemptions;
    Allowed m_allowed;
    Promise m_promise;
};

int g_replays = 0;

ReplayResult replay(const fs::path &fixture, const fs::path &scratch, const std::vector<Step> &steps, bool verbose)
{
    Replay run(fixture, scratch, ++g_replays, verbose);
    return run.run(steps);
}

// ddmin: the steps after the failing one cut first, then halves,
// quarters and single steps taken out. A candidate stays only if the
// same rule fails; a step whose precondition is gone does nothing.
std::vector<Step> shrink(const fs::path &fixture, const fs::path &scratch, std::vector<Step> steps,
                         const Failure &failure)
{
    if (failure.step < 0) {
        return {};
    }
    steps.resize(static_cast<std::size_t>(failure.step) + 1);
    int tries = 0;
    const auto failsTheSame = [&](const std::vector<Step> &candidate) -> std::optional<Failure> {
        if (tries >= ShrinkReplays) {
            return std::nullopt;
        }
        ++tries;
        const auto result = replay(fixture, scratch, candidate, false);
        if (result.failure && result.failure->rule == failure.rule) {
            return result.failure;
        }
        return std::nullopt;
    };
    std::size_t n = 2;
    while (steps.size() >= 2 && tries < ShrinkReplays) {
        const std::size_t chunk = (steps.size() + n - 1) / n;
        bool reduced = false;
        for (std::size_t i = 0; i * chunk < steps.size() && tries < ShrinkReplays; ++i) {
            std::vector<Step> candidate;
            for (std::size_t k = 0; k < steps.size(); ++k) {
                if (k < i * chunk || k >= (i + 1) * chunk) {
                    candidate.push_back(steps[k]);
                }
            }
            if (candidate.empty()) {
                continue;
            }
            if (const auto again = failsTheSame(candidate)) {
                candidate.resize(static_cast<std::size_t>(std::max(again->step, 0)) + 1);
                steps = candidate;
                n = std::max<std::size_t>(n - 1, 2);
                reduced = true;
                break;
            }
        }
        if (!reduced) {
            if (n >= steps.size()) {
                break;
            }
            n = std::min(n * 2, steps.size());
        }
    }
    std::cout << "monkey: shrinking took " << tries << " replays\n";
    return steps;
}

int envInt(const char *name, int fallback)
{
    const QByteArray value = qgetenv(name);
    bool ok = false;
    const int parsed = value.toInt(&ok);
    return ok && parsed > 0 ? parsed : fallback;
}

void reportFailure(std::uint64_t seed, const std::vector<Step> &steps, const Failure &failure)
{
    std::cout << "MONKEY FAILURE seed=" << seed << " step=" << (failure.step + 1) << " rule=" << failure.rule << " "
              << failure.detail << "\n";
    if (failure.step >= 0 && failure.step < static_cast<int>(steps.size())) {
        std::cout << "  the step: " << stepText(steps[failure.step]) << "\n";
    } else {
        std::cout << "  during the setup, before any step\n";
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: monkey_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "monkey_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);

    if (qgetenv("SEABASS_MONKEY_AUDIO") == "1") {
        std::cout << "monkey: track import is not in stage 1 (the fixture carries no audio); skipped\n";
    }

    const QByteArray replayText = qgetenv("SEABASS_MONKEY_REPLAY");
    if (!replayText.isEmpty()) {
        const auto steps = parseSteps(replayText.toStdString());
        if (!steps) {
            return 2;
        }
        std::cout << "monkey: replaying " << steps->size() << " steps\n";
        const auto result = replay(fixture, scratch, *steps, true);
        if (result.failure) {
            reportFailure(0, *steps, *result.failure);
            return 1;
        }
        std::cout << "monkey: the replay passed\n";
        fs::remove_all(scratch);
        return 0;
    }

    const int seeds = envInt("SEABASS_MONKEY_SEEDS", 3);
    const int count = envInt("SEABASS_MONKEY_STEPS", 25);
    const int first = envInt("SEABASS_MONKEY_FIRST_SEED", 1);
    std::vector<int> did(KindCount, 0);
    int overPlayerOrder = 0;
    for (int s = 0; s < seeds; ++s) {
        const auto seed = static_cast<std::uint64_t>(first + s);
        const auto steps = generateSteps(seed, count);
        std::cout << "monkey: seed " << seed << ", " << steps.size() << " steps\n";
        const auto result = replay(fixture, scratch, steps, true);
        if (result.failure) {
            reportFailure(seed, steps, *result.failure);
            const auto shrunk = shrink(fixture, scratch, steps, *result.failure);
            std::cout << "SEABASS_MONKEY_REPLAY=" << stepsText(shrunk) << "\n";
            std::cout << "steps: " << shrunk.size() << "\n";
            return 1;
        }
        for (int k = 0; k < KindCount; ++k) {
            did[k] += result.did[k];
        }
        overPlayerOrder += result.overPlayerOrder;
    }

    bool idle = false;
    std::cout << "monkey: steps that did something:";
    for (int k = 0; k < KindCount; ++k) {
        std::cout << " " << KindNames[k] << "=" << did[k];
        idle = idle || did[k] == 0;
    }
    std::cout << "\n";
    std::cout << "monkey: saves over an order the player gave since the last sync: " << overPlayerOrder << "\n";
    if (idle) {
        std::cout << "MONKEY FAILURE rule=0 a kind of step never did anything in the whole run; "
                     "raise SEABASS_MONKEY_STEPS or look at its precondition\n";
        return 1;
    }
    fs::remove_all(scratch);
    std::cout << "monkey: " << seeds << " seeds of " << count << " steps passed\n";
    return 0;
}
