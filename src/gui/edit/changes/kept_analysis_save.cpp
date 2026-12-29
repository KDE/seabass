// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/kept_analysis_save.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"
#include "storageprobe/disk_space.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "track-reanalysis";

// A missing ledger is an empty one; one that cannot be believed is none.
struct SaveLedger
{
    infrastructure::local::AnalysisLedger ledger;
    bool believed = false;
    bool incomplete = false;
};

// The kept files a save's store touched, for the names Browse counts by.
struct TouchedKeptFiles
{
    std::set<std::string> files;
};

}  // namespace

std::string keptRekordboxAnalysisFileOf(const std::string &stickRoot, const std::string &ledgerKey)
{
    return ledgerKey.empty() || stickRoot.empty()
               ? std::string()
               : pathToUtf8(infrastructure::local::keptRekordboxAnalysisFile(pathFromUtf8(stickRoot), ledgerKey));
}

std::string keptRekordboxRecordFileOf(const std::string &stickRoot, const std::string &ledgerKey)
{
    return ledgerKey.empty() || stickRoot.empty()
               ? std::string()
               : pathToUtf8(infrastructure::local::keptRekordboxRecordFile(pathFromUtf8(stickRoot), ledgerKey));
}

bool keptFollowsItsTrack(infrastructure::local::KeptRekordboxAnalysis &kept, const std::vector<std::string> &rowDats,
                         const std::string &stickPath, const std::string &stickRoot)
{
    // Two files of almost the same name share one kept original (#479): it
    // is the one's it was kept of.
    if (kept.stickPath != stickPath) {
        return false;
    }
    const auto key = [](const std::string &path) { return application::normalizedPathKey(path); };
    std::map<std::string, std::string> notKept;  // by key, as a row spells it
    for (const std::string &dat : rowDats) {
        if (dat.size() > 1 && dat.front() == '/') {
            notKept.emplace(key(dat), dat);
        }
    }
    infrastructure::local::KeptAnlzFileSet *unnamed = nullptr;
    for (auto &set : kept.files) {
        if (notKept.erase(key(set.datPath)) > 0) {
            continue;
        }
        if (unnamed != nullptr) {
            return false;
        }
        unnamed = &set;
    }
    if (unnamed == nullptr || !unnamed->dat || notKept.size() != 1) {
        return false;
    }
    const std::string &dat = notKept.begin()->second;
    const auto bytes = infrastructure::readWholeFile(
        infrastructure::longPathSafe(pathFromUtf8(stickRoot) / pathFromUtf8(dat.substr(1))));
    const std::optional<std::string> place = bytes ? anlzPlaceOf(*bytes) : std::nullopt;
    if (!place || key(*place) != key(stickPath) || !analysisInItsFolder(dat, *place)) {
        return false;
    }
    unnamed->datPath = dat;
    return true;
}

KeptAudioFile keptAudioFile(const std::string &file, std::uintmax_t bytes, const std::string &stickRoot)
{
    std::string stored = file;
    if (infrastructure::lookAt(pathFromUtf8(file)).notThere()) {
        infrastructure::paths::FolderNames folders;
        const auto others = infrastructure::paths::otherAccentForms(file, stickRoot, folders);
        if (others.files.size() != 1 || others.cannotTell) {
            return {};
        }
        stored = others.files.front();
    }
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(infrastructure::longPathSafe(pathFromUtf8(stored)), ec);
    if (ec) {
        return {};
    }
    return {stored, size == bytes};
}

infrastructure::local::StickKeptRekordboxAnalysisStore &saveKeptRekordboxStore(SaveContext &ctx,
                                                                              const std::string &stickRoot)
{
    const std::string key = "kept-rekordbox-analysis:" + application::normalizedPathKey(stickRoot);
    return ctx.shared<infrastructure::local::StickKeptRekordboxAnalysisStore>(key, [&]() {
        auto made = std::make_unique<infrastructure::local::StickKeptRekordboxAnalysisStore>(pathFromUtf8(stickRoot));
        bool created = false;
        auto &touched = ctx.sharedForWholeSave<TouchedKeptFiles>(key + ":touched", [&created]() {
            created = true;
            return std::make_unique<TouchedKeptFiles>();
        });
        if (created) {
            // After the save, landed or taken back: each file as it is on
            // the stick then.
            ctx.onAfterCommit([&ctx, key, stickRoot](const SaveContext::AfterCommit &) {
                if (const auto *files = ctx.sharedForWholeSaveIfPresent<TouchedKeptFiles>(key + ":touched")) {
                    noteKeptAnalysisFilesChanged(pathFromUtf8(stickRoot), files->files);
                }
            });
        }
        made->setBeforeChange([&ctx, &touched](const std::string &file) {
            BackupTarget target;
            target.file = file;
            target.label = Label;
            target.removeOnRestoreIfAbsent = true;
            ctx.backupAllNow({target});
            ctx.protectForThisChange(file);
            touched.files.insert(file);
        });
        return made;
    });
}

const infrastructure::local::AnalysisLedger *saveAnalysisLedger(SaveContext &ctx, const std::string &stickRoot)
{
    const auto &read = ctx.sharedForWholeSave<SaveLedger>(
        "kept-rekordbox-analysis:ledger:" + application::normalizedPathKey(stickRoot), [&]() {
            auto made = std::make_unique<SaveLedger>();
            std::string error;
            infrastructure::local::AnalysisLedgerFault fault = infrastructure::local::AnalysisLedgerFault::None;
            std::string incompleteSince;
            made->ledger =
                infrastructure::local::readAnalysisLedger(pathFromUtf8(stickRoot), &error, &fault, &incompleteSince);
            made->believed = fault == infrastructure::local::AnalysisLedgerFault::None;
            made->incomplete = !incompleteSince.empty();
            return made;
        });
    return read.believed ? &read.ledger : nullptr;
}

bool ledgerIncomplete(SaveContext &ctx, const std::string &stickRoot)
{
    saveAnalysisLedger(ctx, stickRoot);
    const auto *read = ctx.sharedForWholeSaveIfPresent<SaveLedger>("kept-rekordbox-analysis:ledger:"
                                                                   + application::normalizedPathKey(stickRoot));
    return read != nullptr && read->believed && read->incomplete;
}

namespace
{

// Seabass's rekordbox grids as the stick records them, read once per save:
// the ledger's at once, the kept entries' heads only when asked.
struct SeabassGrids
{
    std::set<std::string> ledger;
    std::optional<std::set<std::string>> kept;
};

SeabassGrids &saveSeabassGrids(SaveContext &ctx, const std::string &stickRoot)
{
    return ctx.sharedForWholeSave<SeabassGrids>(
        "kept-rekordbox-analysis:seabass-grids:" + application::normalizedPathKey(stickRoot), [&]() {
            auto made = std::make_unique<SeabassGrids>();
            if (const auto *ledger = saveAnalysisLedger(ctx, stickRoot)) {
                for (const auto &[key, entry] : *ledger) {
                    if (!entry.rekordboxGrid.empty()) {
                        made->ledger.insert(entry.rekordboxGrid);
                    }
                }
            }
            return made;
        });
}

std::function<std::optional<std::uint64_t>(const std::string &)> &bytesAvailableHook()
{
    static std::function<std::optional<std::uint64_t>(const std::string &)> hook;
    return hook;
}

}  // namespace

bool ledgerBelieved(SaveContext &ctx, const std::string &stickRoot)
{
    return saveAnalysisLedger(ctx, stickRoot) != nullptr;
}

bool isSeabassRekordboxGrid(SaveContext &ctx, const std::string &stickRoot, const std::string &grid,
                            const infrastructure::local::KeptRekordboxRecord *own)
{
    if (grid.empty()) {
        return false;
    }
    if (own && std::find(own->seabassGrids.begin(), own->seabassGrids.end(), grid) != own->seabassGrids.end()) {
        return true;
    }
    SeabassGrids &grids = saveSeabassGrids(ctx, stickRoot);
    if (grids.ledger.count(grid) > 0) {
        return true;
    }
    if (!grids.kept) {
        std::string error;
        const auto heads = infrastructure::local::keptRekordboxSeabassGrids(pathFromUtf8(stickRoot), &error);
        grids.kept = std::set<std::string>(heads.begin(), heads.end());
    }
    return grids.kept->count(grid) > 0;
}

KeepOriginal keepOriginalDecision(const std::string &gridNow, bool gridIsSeabass, bool ledgerBelieved,
                                  const infrastructure::local::KeptRekordboxAnalysis *kept,
                                  const infrastructure::local::KeptRekordboxRecord *record)
{
    // A ledger that cannot be believed (damaged, unreadable) is not one
    // that knows nothing: the grid may be Seabass's own, and keeping it
    // as rekordbox's original would be a lie Restore later tells.
    if (!kept) {
        return gridIsSeabass ? KeepOriginal::Nothing : ledgerBelieved ? KeepOriginal::KeepNow : KeepOriginal::CannotTell;
    }
    // The kept entry and its record are the evidence for their track, the
    // ledger none: without the record nothing tells Seabass's grids.
    if (!record) {
        return KeepOriginal::CannotTell;
    }
    // A grid that cannot be told (none in the file) is no evidence of a
    // newer analysis: the kept one stays.
    if (gridNow.empty() || gridNow == kept->originalGrid || gridIsSeabass) {
        return KeepOriginal::KeptStays;
    }
    return KeepOriginal::ChangedOutside;
}

std::string keptEngineOriginalFingerprint(const application::KeptEngineAnalysis &entry)
{
    const auto value = [](const application::EngineSqlValue &v) {
        std::string real(sizeof v.real, '\0');
        std::memcpy(real.data(), &v.real, sizeof v.real);
        return std::to_string(static_cast<int>(v.type)) + ":" + std::to_string(v.integer) + ":" + real + ":"
               + std::to_string(v.bytes.size()) + ":" + v.bytes + "\n";
    };
    const application::EngineAnalysisColumns &c = entry.original;
    std::string text = "track:" + std::to_string(entry.trackId) + "\n";
    for (const auto *v : {&c.isAnalyzed, &c.isBeatGridLocked, &c.bpm, &c.bpmAnalyzed, &c.key, &c.trackData,
                          &c.overviewWaveFormData, &c.beatData}) {
        text += value(*v);
    }
    text += c.overviewFile ? "file:" + std::to_string(c.overviewFile->size()) + ":" + *c.overviewFile : "no file";
    return infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(std::string_view(text)));
}

std::vector<infrastructure::local::KeptCueMove> withCueMoves(const std::vector<infrastructure::local::KeptCueMove> &kept,
                                                             const std::vector<infrastructure::local::KeptCueMove> &made)
{
    std::vector<infrastructure::local::KeptCueMove> merged = kept;
    for (const auto &move : made) {
        const auto earlier = std::find_if(merged.begin(), merged.end(), [&](const auto &e) {
            return e.library == move.library && e.hot == move.hot && e.pad == move.pad && e.loop == move.loop
                   && std::abs(e.newMs - move.oldMs) < 1.0 && (!e.loop || std::abs(e.newEndMs - move.oldEndMs) < 1.0);
        });
        if (earlier != merged.end()) {
            earlier->newMs = move.newMs;
            earlier->newEndMs = move.newEndMs;
        } else {
            merged.push_back(move);
        }
    }
    return merged;
}

std::optional<std::uint64_t> stickBytesAvailable(const std::string &stickRoot)
{
    if (bytesAvailableHook()) {
        return bytesAvailableHook()(stickRoot);
    }
    std::error_code ec;
    const std::filesystem::space_info info = storageprobe::diskSpace(pathFromUtf8(stickRoot), ec);
    return ec ? std::nullopt : std::optional<std::uint64_t>(info.available);
}

void setStickBytesAvailableForTesting(
    std::function<std::optional<std::uint64_t>(const std::string &stickRoot)> measure)
{
    bytesAvailableHook() = std::move(measure);
}

namespace
{

namespace fs = std::filesystem;

// What the playlist menu counts by, per stick (by its identity, not where
// it is mounted): the kept folders' names, and for each playlist the
// names its tracks' kept entries would have. `version` grows with every
// change noted, so a listing that started before one is not stored.
struct StickNames
{
    fs::path root;
    std::shared_ptr<const KeptAnalysisNames> names;
    std::uint64_t version = 0;
    std::map<std::string, std::vector<std::string>> playlists;
};

struct NameCache
{
    std::mutex mutex;
    std::map<std::string, StickNames> byStick;
};

NameCache &nameCache()
{
    static NameCache cache;
    return cache;
}

std::set<std::string> fileNamesIn(const fs::path &dir)
{
    std::set<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        names.insert(pathToUtf8(it->path().filename()));
    }
    return names;
}

std::string rootKey(const fs::path &root)
{
    return application::normalizedPathKey(pathToUtf8(root));
}

constexpr std::string_view RekordboxEntrySuffix = ".tsv.gz";
constexpr std::string_view RekordboxRecordSuffix = ".seabass.tsv";

bool endsWith(const std::string &name, std::string_view suffix)
{
    return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The Engine entry's file name of the track whose rekordbox entry is
// `entryName`: both are named by the same hash of the track's key.
std::string engineNameOf(const std::string &entryName)
{
    return entryName.substr(0, entryName.size() - RekordboxEntrySuffix.size()) + ".tsv";
}

// What a record said, by its file's size and modification time: a warm
// after every save reads only the records that changed (a stat each for
// the rest). The two fields that change what is read here change the
// record's length too (engineKept "-" or a fingerprint, seabassGrids one
// more), so a FAT stick's two-second time step does not hide a rewrite.
// A record a save touched is read afresh regardless
// (noteKeptAnalysisFilesChanged()).
struct RecordSeen
{
    std::uintmax_t size = 0;
    fs::file_time_type modified;
    bool keptEngine = false;
};

struct RecordCache
{
    std::mutex mutex;
    std::map<std::string, RecordSeen> byFile;
    // Up by one each time records are forgotten (a stick gone): a read
    // that started before is not stored, so a warm still listing the
    // stick that went cannot put its records back.
    std::uint64_t epoch = 0;
};

RecordCache &recordCache()
{
    static RecordCache cache;
    return cache;
}

// Whether the record beside the rekordbox entry `entry` says Analyse again
// kept the player's analysis too; a record missing or unreadable says not.
bool recordKeptEngine(const fs::path &entry)
{
    const fs::path file = infrastructure::local::keptRekordboxRecordFileBeside(entry);
    const std::string key = application::normalizedPathKey(pathToUtf8(file));
    std::error_code sizeEc;
    std::error_code timeEc;
    const std::uintmax_t size = fs::file_size(file, sizeEc);
    const fs::file_time_type modified = seabass::infrastructure::lastWriteTime(file, timeEc);
    RecordCache &cache = recordCache();
    std::uint64_t epoch = 0;
    {
        std::lock_guard lock(cache.mutex);
        epoch = cache.epoch;
    }
    if (!sizeEc && !timeEc) {
        std::lock_guard lock(cache.mutex);
        if (const auto seen = cache.byFile.find(key);
            seen != cache.byFile.end() && seen->second.size == size && seen->second.modified == modified) {
            return seen->second.keptEngine;
        }
    }
    const auto read = infrastructure::local::readKeptRekordboxRecordFile(file);
    const bool keptEngine = read.status == infrastructure::local::KeptRekordboxRecordLookup::Status::Found
                            && !read.record.engineKept.empty();
    std::lock_guard lock(cache.mutex);
    if (cache.epoch != epoch) {
        return keptEngine;
    }
    if (!sizeEc && !timeEc) {
        cache.byFile[key] = RecordSeen{size, modified, keptEngine};
    } else {
        cache.byFile.erase(key);
    }
    return keptEngine;
}

std::mutex &recordReadHookMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::function<void(const fs::path &)> &recordReadHook()
{
    static std::function<void(const fs::path &)> hook;
    return hook;
}

std::shared_ptr<const KeptAnalysisNames> listNames(const fs::path &root, const application::CancellationToken *cancel)
{
    auto names = std::make_shared<KeptAnalysisNames>();
    const fs::path rekordboxDir = infrastructure::paths::stickKeptRekordboxAnalysisDir(root);
    names->rekordbox = fileNamesIn(rekordboxDir);
    names->engine = fileNamesIn(infrastructure::paths::stickKeptEngineAnalysisDir(root));
    // Only a record whose track has an Engine entry too can name one.
    for (const std::string &name : names->rekordbox) {
        if (cancel) {
            cancel->throwIfCancelled();
        }
        if (!endsWith(name, RekordboxEntrySuffix) || names->engine.count(engineNameOf(name)) == 0) {
            continue;
        }
        std::function<void(const fs::path &)> hook;
        {
            std::lock_guard lock(recordReadHookMutex());
            hook = recordReadHook();
        }
        if (hook) {
            hook(rekordboxDir / pathFromUtf8(name));
        }
        if (recordKeptEngine(rekordboxDir / pathFromUtf8(name))) {
            names->rekordboxWithEngine.insert(name);
        }
    }
    return names;
}

// Whether the rekordbox entry `name` goes back with the player's analysis.
bool withEngine(const KeptAnalysisNames &names, const std::string &name)
{
    return names.rekordboxWithEngine.count(name) > 0 && names.engine.count(engineNameOf(name)) > 0;
}

}  // namespace

std::shared_ptr<const KeptAnalysisNames> relistKeptAnalysisNames(const std::string &stickId, const fs::path &root,
                                                                 const application::CancellationToken *cancel)
{
    NameCache &cache = nameCache();
    std::uint64_t version = 0;
    {
        std::lock_guard lock(cache.mutex);
        StickNames &stick = cache.byStick[stickId];
        if (rootKey(stick.root) != rootKey(root)) {
            stick = StickNames{root, nullptr, stick.version + 1, {}};
        }
        version = stick.version;
    }
    // Asked after the version is taken: a stick that goes has its readers
    // told to stop first and its names forgotten then, so a listing that
    // begins after that ends here, and does not bring them back.
    if (cancel) {
        cancel->throwIfCancelled();
    }
    auto names = listNames(root, cancel);
    std::lock_guard lock(cache.mutex);
    StickNames &stick = cache.byStick[stickId];
    if (stick.version == version) {
        stick.names = names;
    }
    return names;
}

std::uint64_t keptAnalysisVersion(const std::string &stickId)
{
    NameCache &cache = nameCache();
    std::lock_guard lock(cache.mutex);
    const auto stick = cache.byStick.find(stickId);
    return stick == cache.byStick.end() ? 0 : stick->second.version;
}

std::string keptPlaylistKey(const std::string &path, const std::vector<std::string> &titles)
{
    if (titles.empty()) {
        return path;
    }
    std::string key;
    for (const std::string &title : titles) {
        key += '\x1f' + title;
    }
    return key;
}

void noteKeptAnalysisPlaylist(const std::string &stickId, const fs::path &root, const std::string &playlist,
                  std::vector<std::string> names, const std::uint64_t version)
{
    NameCache &cache = nameCache();
    std::lock_guard lock(cache.mutex);
    StickNames &stick = cache.byStick[stickId];
    if (stick.version != version) {
        // The names were forgotten meanwhile (the stick went away): the
        // note is stale and must not land. The check runs before the root
        // reset below, so a first-seen stick or a new root, whose note
        // resets the entry itself, still stores.
        return;
    }
    if (rootKey(stick.root) != rootKey(root)) {
        stick = StickNames{root, nullptr, stick.version + 1, {}};
    }
    stick.playlists[playlist] = std::move(names);
}

std::shared_ptr<const KeptAnalysisNames> keptAnalysisNamesOf(const std::string &stickId, const fs::path &stickRoot,
                                                             const application::CancellationToken *cancel)
{
    NameCache &cache = nameCache();
    const std::string id = stickId.empty() ? "root:" + rootKey(stickRoot) : stickId;
    {
        std::lock_guard lock(cache.mutex);
        if (const auto found = cache.byStick.find(id);
            found != cache.byStick.end() && found->second.names && rootKey(found->second.root) == rootKey(stickRoot)) {
            return found->second.names;
        }
    }
    return relistKeptAnalysisNames(id, stickRoot, cancel);
}

void noteKeptAnalysisFilesChanged(const fs::path &stickRoot, const std::set<std::string> &files)
{
    const fs::path rekordboxDir = infrastructure::paths::stickKeptRekordboxAnalysisDir(stickRoot);
    const fs::path engineDir = infrastructure::paths::stickKeptEngineAnalysisDir(stickRoot);
    // A record written again may say otherwise about the player's
    // analysis: read before the lock is taken (a few hundred bytes, and
    // only for a record a save or a removal touched).
    std::map<std::string, bool> recordsNow;
    for (const std::string &file : files) {
        const fs::path path = pathFromUtf8(file);
        const std::string name = pathToUtf8(path.filename());
        if (rootKey(path.parent_path()) != rootKey(rekordboxDir) || !endsWith(name, RekordboxRecordSuffix)) {
            continue;
        }
        const std::string entry =
            name.substr(0, name.size() - RekordboxRecordSuffix.size()) + std::string(RekordboxEntrySuffix);
        {
            RecordCache &cache = recordCache();
            std::lock_guard lock(cache.mutex);
            cache.byFile.erase(application::normalizedPathKey(pathToUtf8(path)));
        }
        recordsNow[entry] = recordKeptEngine(rekordboxDir / pathFromUtf8(entry));
    }
    NameCache &cache = nameCache();
    std::lock_guard lock(cache.mutex);
    for (auto &[id, stick] : cache.byStick) {
        if (rootKey(stick.root) != rootKey(stickRoot)) {
            continue;
        }
        ++stick.version;
        if (!stick.names) {
            continue;
        }
        auto names = std::make_shared<KeptAnalysisNames>(*stick.names);
        for (const std::string &file : files) {
            const fs::path path = pathFromUtf8(file);
            const std::string dir = rootKey(path.parent_path());
            std::set<std::string> *into = dir == rootKey(rekordboxDir) ? &names->rekordbox
                                          : dir == rootKey(engineDir)  ? &names->engine
                                                                       : nullptr;
            if (into == nullptr) {
                continue;
            }
            std::error_code ec;
            const std::string name = pathToUtf8(path.filename());
            if (fs::exists(fs::symlink_status(path, ec))) {
                into->insert(name);
            } else {
                into->erase(name);
            }
        }
        for (const auto &[entry, kept] : recordsNow) {
            if (kept) {
                names->rekordboxWithEngine.insert(entry);
            } else {
                names->rekordboxWithEngine.erase(entry);
            }
        }
        stick.names = std::move(names);
    }
}

void forgetKeptRecordsUnder(const fs::path &stickRoot)
{
    const std::string root = rootKey(stickRoot);
    RecordCache &records = recordCache();
    std::lock_guard lock(records.mutex);
    ++records.epoch;
    std::erase_if(records.byFile, [&](const auto &entry) { return entry.first.rfind(root + "/", 0) == 0; });  // path-ok: record files below the stick root
}

void setKeptRecordReadHookForTesting(std::function<void(const fs::path &record)> hook)
{
    std::lock_guard lock(recordReadHookMutex());
    recordReadHook() = std::move(hook);
}

int keptRecordsCachedForTesting(const fs::path &stickRoot)
{
    const std::string root = rootKey(stickRoot);
    RecordCache &records = recordCache();
    std::lock_guard lock(records.mutex);
    return static_cast<int>(std::count_if(records.byFile.begin(), records.byFile.end(),
                                          [&](const auto &entry) { return entry.first.rfind(root + "/", 0) == 0; }));  // path-ok: record files below the stick root
}

void forgetKeptAnalysisNames(const std::string &stickId)
{
    std::optional<fs::path> root;
    {
        NameCache &cache = nameCache();
        std::lock_guard lock(cache.mutex);
        if (const auto stick = cache.byStick.find(stickId); stick != cache.byStick.end()) {
            root = stick->second.root;
            // Kept, its version up and nothing in it, rather than erased: a
            // listing that started before then finds another version and
            // is not stored (relistKeptAnalysisNames()).
            stick->second = StickNames{stick->second.root, nullptr, stick->second.version + 1, {}};
        }
    }
    // What its records said goes with it: another stick may come at the
    // same mount point.
    if (root) {
        forgetKeptRecordsUnder(*root);
    }
}

void forgetKeptAnalysisNames()
{
    {
        NameCache &cache = nameCache();
        std::lock_guard lock(cache.mutex);
        for (auto &[id, stick] : cache.byStick) {
            stick = StickNames{stick.root, nullptr, stick.version + 1, {}};
        }
    }
    RecordCache &records = recordCache();
    std::lock_guard lock(records.mutex);
    ++records.epoch;
    records.byFile.clear();
}

int keptCountFromCache(const std::string &stickId, const std::string &playlist, int *withEngineCount)
{
    if (withEngineCount) {
        *withEngineCount = 0;
    }
    NameCache &cache = nameCache();
    std::lock_guard lock(cache.mutex);
    const auto stick = cache.byStick.find(stickId);
    if (stick == cache.byStick.end() || !stick->second.names) {
        return -1;
    }
    // Nothing of rekordbox's kept: no playlist has an original.
    if (stick->second.names->rekordbox.empty()) {
        return 0;
    }
    const auto listed = stick->second.playlists.find(playlist);
    if (listed == stick->second.playlists.end()) {
        return -1;
    }
    const KeptAnalysisNames &names = *stick->second.names;
    int count = 0;
    for (const std::string &name : listed->second) {
        if (names.rekordbox.count(name) == 0) {
            continue;
        }
        ++count;
        if (withEngineCount && withEngine(names, name)) {
            ++*withEngineCount;
        }
    }
    return count;
}

KeptOriginal keptOriginalFromCache(const std::string &stickId, const fs::path &stickRoot, const std::string &pathKey)
{
    if (pathKey.empty()) {
        return KeptOriginal::None;
    }
    const std::string name = pathToUtf8(infrastructure::local::keptRekordboxAnalysisFile(stickRoot, pathKey).filename());
    NameCache &cache = nameCache();
    std::lock_guard lock(cache.mutex);
    const auto stick = cache.byStick.find(stickId);
    if (stick == cache.byStick.end() || !stick->second.names || rootKey(stick->second.root) != rootKey(stickRoot)) {
        return KeptOriginal::Unknown;
    }
    const KeptAnalysisNames &names = *stick->second.names;
    if (names.rekordbox.count(name) == 0) {
        return KeptOriginal::None;
    }
    return withEngine(names, name) ? KeptOriginal::RekordboxWithEngine : KeptOriginal::Rekordbox;
}

}  // namespace seabass::gui
