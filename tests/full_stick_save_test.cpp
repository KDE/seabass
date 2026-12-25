// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Saves on a stick that is nearly full (#470): nothing of the stick changes
// unless all of it can be put back, and what could not be put back is said.
//
//   full_stick_save_test <tests/fixtures/one_stick_two_catalogs>
//
// The full stick is made up: what Seabass measures goes by a capacity set
// here, less what the stick's folder holds. The writes themselves land
// whatever they take, so this shows what is refused and what is asked for,
// not how a real file system fails a write.

#include <QCoreApplication>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

#include "fixture_copy.hpp"
#include "scratch_path.hpp"
// After the rest: sqlcipher_dyn.hpp has constants sqlite3.h would replace.
#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace backup = infrastructure::backup;

namespace
{

using Changes = std::vector<std::shared_ptr<PendingChange>>;

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

fs::path fixture;

constexpr std::uint64_t Kib = 1024;
constexpr std::uint64_t Mib = 1024 * Kib;
constexpr std::uint64_t Plenty = std::uint64_t{1} << 40;
const char *const Playlist = "Full Stick";
const QStringList AllThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

// What the made-up stick takes, in clusters of 4 KB.
std::uint64_t usedBytes(const fs::path &root)
{
    constexpr std::uint64_t Cluster = 4096;
    std::uint64_t used = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        const std::uintmax_t size = it->is_regular_file(entryEc) ? it->file_size(entryEc) : 0;
        used += entryEc ? 0 : (static_cast<std::uint64_t>(size) + Cluster - 1) / Cluster * Cluster;
    }
    return used;
}

struct Stick
{
    fs::path root, pioneer, engine;
    std::string engineDb;
    // One track all three libraries list, and Engine's id of it.
    domain::Track track;
    std::string engineId;
    std::uint64_t capacity = Plenty;

    explicit Stick(const std::string &name)
        : root(testing::scratchRoot() / "full_stick_save_test" / name), pioneer(root / "PIONEER"), engine(root / "Engine Library"),
          engineDb(pathToUtf8(engine / "Database2" / "m.db"))
    {
        std::error_code ec;
        fs::remove_all(root, ec);
        testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
        check(!ec, name + ": the rekordbox side copies: " + ec.message());
        fs::copy(fixture / "engine", engine, fs::copy_options::recursive, ec);
        check(!ec, name + ": the Engine side copies: " + ec.message());
        nameATrackInAllThree();
        // As any earlier save leaves it, so that a save and its undo leave it
        // alone.
        setImportCounter(0);
        backup::setFreeBytesMeterForTesting([this](const fs::path &path) -> std::optional<std::uint64_t> {
            if (!application::pathIsAtOrUnder(pathToUtf8(path), pathToUtf8(root))) {
                return Plenty;
            }
            const std::uint64_t used = usedBytes(root);
            return used >= capacity ? 0 : capacity - used;
        });
    }
    ~Stick()
    {
        backup::setFreeBytesMeterForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Stick(const Stick &) = delete;
    Stick &operator=(const Stick &) = delete;

    void leave(std::uint64_t bytes) { capacity = usedBytes(root) + bytes; }
    void makeRoom() { capacity = Plenty; }

    QString pioneerQ() const { return pathToQString(pioneer); }
    QString engineQ() const { return pathToQString(engine); }
    std::string backups() const { return backup::backupDirForStickRoot(pathToUtf8(root)); }

    int records() const
    {
        std::error_code ec;
        int n = 0;
        for (fs::directory_iterator it(pathFromUtf8(backups()), ec), end; !ec && it != end; it.increment(ec)) {
            n += it->is_directory() ? 1 : 0;
        }
        return n;
    }

    // Every file of the libraries. Not SQLite's -shm nor an empty -wal,
    // which hold nothing.
    std::map<std::string, std::string> contents() const
    {
        std::map<std::string, std::string> out;
        for (const fs::path &library : {pioneer, engine}) {
            for (const auto &entry : fs::recursive_directory_iterator(library)) {
                const std::string name = pathToGenericUtf8(entry.path().lexically_relative(root));
                if (entry.is_regular_file() && !name.ends_with("-shm") && !(name.ends_with("-wal") && entry.file_size() == 0)) {
                    out[name] = testing::fileBytes(entry.path());
                }
            }
        }
        return out;
    }

    // Engine's record of the last import: `apart` from export.pdb's.
    void setImportCounter(std::uint64_t apart)
    {
        const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(engine), pathToUtf8(pioneer));
        std::string error;
        check(state.error.empty()
                  && infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(engine), state.librarySequence + apart, &error),
              "the import counter is set: " + state.error + error);
    }

private:
    // The fixture's Engine side names other files, so one of its rows is
    // pointed at a file both rekordbox libraries list once.
    void nameATrackInAllThree()
    {
        const auto count = [](const std::vector<domain::Track> &tracks) {
            std::map<std::string, int> times;
            for (const auto &each : tracks) {
                ++times[application::normalizedPathKey(each.filePath)];
            }
            return times;
        };
        infrastructure::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(pioneer));
        auto inOneLibrary = count(application::ScanLibrary(oneLibrary).execute());
        infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(pioneer));
        const auto tracks = application::ScanLibrary(rekordbox).execute();
        auto inRekordbox = count(tracks);
        for (const auto &each : tracks) {
            const std::string key = application::normalizedPathKey(each.filePath);
            const std::string relative = pathToGenericUtf8(pathFromUtf8(each.filePath).lexically_relative(engine));
            if (each.filePath.empty() || inRekordbox[key] != 1 || inOneLibrary[key] != 1
                || relative.find('\'') != std::string::npos) {
                continue;
            }
            track = each;
            engineId = std::to_string(testing::sqlScalar(engineDb, "SELECT MIN(id) FROM Track;"));
            check(testing::sqlExec(engineDb, "UPDATE Track SET path = '" + relative + "', filename = '"
                                                 + pathToUtf8(pathFromUtf8(each.filePath).filename())
                                                 + "' WHERE id = " + engineId + ";"),
                  "an Engine row names the file");
            return;
        }
        check(false, "the fixture has a track that both rekordbox libraries list once");
    }
};

// One save, or one undo, as the edit session runs it, which takes the note of
// the save away when it ended well.
SaveLoopResult save(const Stick &stick, const Changes &changes)
{
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
    // Nothing measured: how full the disk under this test is does not decide
    // whether backups are released.
    ctx.setMeasuredSpaceForTesting({});
    SaveLoopResult result = runSaveLoop(changes, ctx);
    if (result.error.isEmpty()) {
        backup::clearSaveInProgress(stick.backups());
    }
    return result;
}

SaveLoopResult undo(const Stick &stick, const SaveLoopResult &saved)
{
    check(!saved.backups.empty(), "a save that wrote leaves backups to undo from");
    return save(stick, {std::make_shared<RestoreBackupsChange>(saved.backups)});
}

bool has(const std::string &text, const char *part)
{
    return text.find(part) != std::string::npos;
}

bool refusedForRoom(const SaveLoopResult &result)
{
    const std::string error = result.error.toStdString();
    return has(error, "not enough room on the stick") && has(error, "MB free") && has(error, "MB is free")
        && has(error, "Nothing was changed") && result.appliedIds.isEmpty() && result.backups.empty();
}

void same(const std::map<std::string, std::string> &before, const std::map<std::string, std::string> &after,
          const std::string &what)
{
    for (const auto &[name, bytes] : before) {
        check(after.count(name) && after.at(name) == bytes, what + ": " + name + " byte for byte");
    }
    for (const auto &[name, bytes] : after) {
        check(before.count(name) != 0, what + ": " + name + " was not there before");
    }
}

using Make = std::function<Changes(const Stick &)>;

// Into DeviceLibrary, its OneLibrary copy, and Engine.
Changes rating(const Stick &stick)
{
    domain::MetadataRestoreProposal proposal;
    proposal.storedId = "stored";
    proposal.stickTrack = stick.track;
    proposal.ratingOffered = true;
    proposal.rating = stick.track.rating.value_or(0) == 4 ? 2 : 4;
    return {std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                    QString::fromStdString(stick.track.sourceId), proposal),
            std::make_shared<RestoreMetadataChange>(QStringLiteral("engine"), stick.engineQ(), QString::fromStdString(stick.engineId),
                                                    proposal)};
}

Changes playlistAdd(const Stick &stick)
{
    return {std::make_shared<AddToPlaylistChange>(stick.pioneerQ(), stick.engineQ(), Playlist, stick.track.filePath,
                                                  QStringLiteral("T"), AllThree)};
}

// `track`'s cues 5 ms later, on its OneLibrary row alone.
std::shared_ptr<PendingChange> cuesLater(const Stick &stick, const domain::Track &track)
{
    domain::MetadataRestoreProposal proposal;
    proposal.storedId = "stored-" + track.sourceId;
    proposal.stickTrack = track;
    proposal.cuesOffered = true;
    proposal.cues = track.cues;
    for (domain::CuePoint &cue : proposal.cues) {
        cue.positionMs += 5.0;
        cue.loopEndMs += cue.isLoop ? 5.0 : 0.0;
    }
    return std::make_shared<RestoreMetadataChange>(QStringLiteral("onelibrary"), stick.pioneerQ(),
                                                   QString::fromStdString(track.sourceId), proposal);
}

// Tracks with cues in OneLibrary, each with an analysis file of its own.
std::vector<domain::Track> oneLibraryTracks(const Stick &stick, std::size_t wanted)
{
    const std::string pioneer = pathToUtf8(stick.pioneer);
    std::vector<domain::Track> tracks;
    std::set<std::string> files;
    for (const domain::Track &track : infrastructure::onelibrary::OneLibraryReader(pioneer).readAll()) {
        const std::string ext =
            track.analysisFile.empty() ? std::string() : infrastructure::rekordbox::extAnlzPath(pioneer, track.analysisFile);
        // Later than the first second: cues in it stay under a restore.
        const bool later = std::any_of(track.cues.begin(), track.cues.end(),
                                       [](const domain::CuePoint &cue) { return cue.positionMs > 2000.0; });
        if (tracks.size() < wanted && later && !ext.empty() && fs::exists(pathFromUtf8(ext))
            && files.insert(application::normalizedPathKey(ext)).second) {
            tracks.push_back(track);
        }
    }
    check(tracks.size() == wanted, "the fixture has enough tracks with cues in OneLibrary");
    return tracks;
}

// Declares `files`, each under a label of its own, and writes them: then
// `after` says how it went.
class WriteFiles : public PendingChange
{
public:
    explicit WriteFiles(std::vector<std::string> files, std::function<ChangeOutcome()> after = ChangeOutcome::success)
        : m_files(std::move(files)), m_after(std::move(after))
    {
    }
    QString id() const override { return QStringLiteral("test:files"); }
    QString description() const override { return QStringLiteral("write files"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (std::size_t i = 0; i < m_files.size(); ++i) {
            targets.push_back({m_files[i], "full-stick-" + std::to_string(i)});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        for (const std::string &file : m_files) {
            if (!infrastructure::writeFileDurablyAtomic(file, "changed\n")) {
                return ChangeOutcome::failure(QStringLiteral("not written"));
            }
        }
        return m_after();
    }

private:
    std::vector<std::string> m_files;
    std::function<ChangeOutcome()> m_after;
};

// Refused with nothing written; with room the same edit saves, and undoes.
void refused(const std::string &name, const Make &make, bool playlist, std::uint64_t room)
{
    Stick stick(name);
    if (playlist) {
        const auto made = save(stick, {std::make_shared<CreatePlaylistChange>(stick.pioneerQ(), stick.engineQ(), Playlist, AllThree)});
        check(made.error.isEmpty(), name + ": the playlist is made: " + made.error.toStdString());
    }
    const auto before = stick.contents();
    const int records = stick.records();
    stick.leave(room);
    const auto full = save(stick, make(stick));
    std::cout << "  " << name << " says: " << full.error.toStdString() << "\n";
    check(refusedForRoom(full), name + ": refused");
    same(before, stick.contents(), name + ": refused");
    check(stick.records() == records, name + ": no backup of it is left");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), name + ": no note of an unfinished save");
    backup::clearSaveInProgress(stick.backups());

    stick.makeRoom();
    const auto start = stick.contents();
    const auto saved = save(stick, make(stick));
    check(saved.error.isEmpty() && saved.warning.isEmpty(),
          name + ": saved once there is room: " + saved.error.toStdString() + saved.warning.toStdString());
    const auto after = stick.contents();
    for (const char *library : {"export.pdb", "exportLibrary.db", "m.db"}) {
        const bool written = std::any_of(after.begin(), after.end(), [&](const auto &file) {
            return pathToUtf8(pathFromUtf8(file.first).filename()) == library && start.count(file.first)
                && start.at(file.first) != file.second;
        });
        check(written, name + ": and it is in " + library);
    }
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), name + ": Undo ends well: " + undone.error.toStdString());
    same(start, stick.contents(), name + ": undone");
}

// A save that fits is not refused, and its undo is not held to what a save has
// to have; nor is a save that writes no database held to a database's need.
void fits()
{
    Stick stick("fits");
    const auto before = stick.contents();
    stick.leave(8 * Mib);
    const auto saved = save(stick, rating(stick));
    check(saved.error.isEmpty() && saved.warning.isEmpty(), "fits: saved: " + saved.error.toStdString());
    check(stick.contents() != before, "fits: and it is on the stick");
    stick.leave(2 * Mib);
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "fits: undone with less than a save needs: " + undone.error.toStdString());
    same(before, stick.contents(), "fits: undone");

    const std::string file = pathToUtf8(stick.pioneer / "MYSETTING.DAT");
    stick.leave(100 * Kib);
    const auto setting = save(stick, {std::make_shared<WriteFiles>(std::vector<std::string>{file})});
    check(setting.error.isEmpty() && testing::fileBytes(pathFromUtf8(file)) == "changed\n",
          "no database: saved: " + setting.error.toStdString());
}

// Adds a section no writer looks at, so that the file is `bytes` larger and
// its backup as well.
void enlarge(const std::string &analysisFile, std::size_t bytes)
{
    using infrastructure::rekordbox::AnlzFile;
    std::string section = "PWV9" + std::string("\0\0\0\x0c", 4);
    const auto length = static_cast<std::uint32_t>(12 + bytes);
    for (int shift = 24; shift >= 0; shift -= 8) {
        section += static_cast<char>((length >> shift) & 0xff);
    }
    section += testing::incompressible(bytes, static_cast<std::uint32_t>(std::hash<std::string>{}(analysisFile) | 1));
    AnlzFile file = AnlzFile::readRaw(analysisFile);
    file.sections.push_back({0x50575639, section});
    file.writeRaw(analysisFile);
}

// The analysis files hold most of what cues of many tracks back up, and which
// they are is in OneLibrary alone: not declared, their backups filled the
// stick halfway through the save.
void manyOneLibraryTracks()
{
    constexpr std::size_t Tracks = 11;  // all the fixture has with an analysis file of its own
    Stick stick("onelibrary-tracks");
    const auto tracks = oneLibraryTracks(stick, Tracks);
    Changes changes;
    for (const domain::Track &track : tracks) {
        enlarge(infrastructure::rekordbox::extAnlzPath(pathToUtf8(stick.pioneer), track.analysisFile), 512 * Kib);
        changes.push_back(cuesLater(stick, track));
    }
    const auto before = stick.contents();
    const int records = stick.records();
    stick.leave(7 * Mib);  // for the database, not for 5.5 MB of analysis files
    const auto full = save(stick, changes);
    std::cout << "  onelibrary-tracks says: " << full.error.toStdString() << "\n";
    check(refusedForRoom(full), "many tracks: refused");
    same(before, stick.contents(), "many tracks: refused");
    check(stick.records() == records, "many tracks: no backup of it is left");
    if (!full.backups.empty()) {
        return;
    }

    stick.makeRoom();
    const auto saved = save(stick, changes);
    check(saved.error.isEmpty(), "many tracks: saved once there is room: " + saved.error.toStdString());
    check(saved.backups.size() == 1, "many tracks: one record holds them all, made before the first write");
    std::size_t written = 0;
    const auto after = stick.contents();
    for (const auto &[file, bytes] : before) {
        written += file.ends_with(".EXT") && after.count(file) && after.at(file) != bytes ? 1 : 0;
    }
    check(written == Tracks, "many tracks: every track's analysis file is written: " + std::to_string(written));
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "many tracks: Undo ends well: " + undone.error.toStdString());
    same(before, stick.contents(), "many tracks: undone");
}

// Two OneLibrary rows for one audio file, each with an analysis file of its
// own: cues go into both, and the change declares its own row's only. The
// other is backed up on the way, and not onto a stick that could then not put
// everything back.
void secondRowOfAFile()
{
    namespace ol = infrastructure::onelibrary;
    Stick stick("second-row");
    const auto tracks = oneLibraryTracks(stick, 2);
    const std::string pioneer = pathToUtf8(stick.pioneer);
    {
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb db(lib, ol::OneLibraryCueWriter::dbPathFor(pioneer), /*readOnly=*/false);
        db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
        db.exec("UPDATE content SET path = (SELECT path FROM content WHERE content_id = " + tracks[0].sourceId
                + ") WHERE content_id = " + tracks[1].sourceId + ";");
    }
    const std::string own = infrastructure::rekordbox::extAnlzPath(pioneer, tracks[0].analysisFile);
    const std::string late = infrastructure::rekordbox::extAnlzPath(pioneer, tracks[1].analysisFile);
    enlarge(late, 6 * Mib);
    const auto before = stick.contents();
    const std::string ownBefore = testing::fileBytes(pathFromUtf8(own));
    const std::string lateBefore = testing::fileBytes(pathFromUtf8(late));
    const int records = stick.records();
    stick.leave(7 * Mib);  // for what is declared
    const auto full = save(stick, {cuesLater(stick, tracks[0])});
    std::cout << "  second-row says: " << full.error.toStdString() << "\n";
    check(has(full.error.toStdString(), "not enough room left on the stick") && has(full.error.toStdString(), "make room"),
          "second row: stopped, and says what next");
    check(full.rolledBack && full.appliedIds.isEmpty() && stick.records() == records, "second row: gone back whole");
    same(before, stick.contents(), "second row: stopped");

    stick.makeRoom();
    const auto saved = save(stick, {cuesLater(stick, tracks[0])});
    check(saved.error.isEmpty(), "second row: saved once there is room: " + saved.error.toStdString());
    check(testing::fileBytes(pathFromUtf8(own)) != ownBefore && testing::fileBytes(pathFromUtf8(late)) != lateBefore,
          "second row: both analysis files are written");
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "second row: Undo ends well: " + undone.error.toStdString());
    same(before, stick.contents(), "second row: undone");
}

// Engine's database is written by a save of OneLibrary cues too, when its
// record of the last import is not level with export.pdb: counted then.
void importRecordNotLevel()
{
    Stick stick("not-level");
    check(testing::sqlExec(stick.engineDb, "INSERT INTO AlbumArt (hash, albumArt) VALUES ('ballast', randomblob(8388608));"),
          "not level: Engine's database is made larger");
    const auto cues = [&] { return Changes{cuesLater(stick, oneLibraryTracks(stick, 1).front())}; };
    const auto start = stick.contents();
    stick.leave(7 * Mib);
    const auto level = save(stick, cues());
    check(level.error.isEmpty() && level.warning.isEmpty(), "not level: a record that is level asks for nothing: "
                                                                + level.error.toStdString() + level.warning.toStdString());
    stick.makeRoom();
    const auto undone = undo(stick, level);
    check(undone.error.isEmpty(), "not level: undone: " + undone.error.toStdString());
    same(start, stick.contents(), "not level: undone");

    stick.setImportCounter(7);
    const auto before = stick.contents();
    stick.leave(7 * Mib);
    const auto full = save(stick, cues());
    std::cout << "  not-level says: " << full.error.toStdString() << "\n";
    check(refusedForRoom(full), "not level: refused");
    same(before, stick.contents(), "not level: refused");
    backup::clearSaveInProgress(stick.backups());

    // A save that writes no library is not refused for it, and leaves the
    // record alone where Engine's database could not be put back.
    stick.setImportCounter(7);
    const std::string was = testing::fileBytes(pathFromUtf8(stick.engineDb));
    stick.leave(7 * Mib);
    const auto setting =
        save(stick, {std::make_shared<WriteFiles>(std::vector<std::string>{pathToUtf8(stick.pioneer / "MYSETTING.DAT")})});
    check(setting.error.isEmpty(), "not level: a setting is saved: " + setting.error.toStdString());
    check(has(setting.warning.toStdString(), "not enough room"), "not level: and says what was left: " + setting.warning.toStdString());
    check(testing::fileBytes(pathFromUtf8(stick.engineDb)) == was, "not level: Engine's database is not written without room");
}

// Engine's cues onto the rekordbox track write no row of export.pdb, but the
// save backs it up on the way: refused before the first write, not there.
void syncCountsExportPdb()
{
    Stick stick("sync-export-pdb");
    const auto sync = [&stick] {
        domain::SyncPlan plan;
        plan.kind = domain::SyncPlan::Kind::BOnly;
        plan.direction = domain::SyncPlan::Direction::ToA;
        plan.match.trackA = stick.track;
        plan.match.trackB.format = "engine";
        plan.match.trackB.sourceId = stick.engineId;
        plan.match.trackB.title = "On Engine";
        plan.cuesToApply = {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "", "synced"}};
        return std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
    };
    std::uint64_t free = 0;
    const auto before = stick.contents();
    backup::setFreeBytesMeterForTesting([&free](const fs::path &) { return std::optional<std::uint64_t>(free); });
    std::uint64_t needed = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        std::vector<BackupTarget> targets = sync()->filesToBackup(ctx);
        std::uint64_t backedUpFirst = 0;
        for (const BackupTarget &target : targets) {
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(pathFromUtf8(target.file), ec);
            backedUpFirst += ec ? 0 : size;
        }
        targets.push_back({pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"), {}});
        const auto room = ctx.shortOfRoom(targets, {});
        check(room.has_value(), "sync: a full stick is short of room");
        needed = room ? room->needed - backedUpFirst : 0;
    }
    free = needed - 1;
    const auto full = save(stick, {sync()});
    check(refusedForRoom(full), "sync: refused before it writes: " + full.error.toStdString());
    same(before, stick.contents(), "sync: refused");
    backup::clearSaveInProgress(stick.backups());
    free = needed;
    const auto saved = save(stick, {sync()});
    check(saved.error.isEmpty(), "sync: saved with one byte more: " + saved.error.toStdString());
}

// The covers a repair brings into the library are counted, and Engine's
// database also for the rest of a batch, which declares nothing.
void covers()
{
    Stick stick("covers");
    infrastructure::engine::ArtworkEntry entry;
    entry.trackId = std::stoll(stick.engineId);
    entry.title = "T";
    entry.imageOnStick = pathToUtf8(stick.pioneer / "Artwork" / "large.jpg");
    fs::create_directories(stick.pioneer / "Artwork");
    std::ofstream(pathFromUtf8(entry.imageOnStick), std::ios::binary) << "\xff\xd8\xff" << testing::incompressible(8 * Mib);
    const auto before = stick.contents();
    stick.leave(4 * Mib);
    const auto large = save(stick, {std::make_shared<RepairArtworkChange>(stick.engineQ(), entry, 1)});
    std::cout << "  covers says: " << large.error.toStdString() << "\n";
    check(refusedForRoom(large), "covers: refused for the cover");
    entry.imageOnStick = pathToUtf8(stick.pioneer / "MYSETTING.DAT");
    stick.leave(512 * Kib);
    const auto rest = save(stick, {std::make_shared<RepairArtworkChange>(stick.engineQ(), entry, 1, false)});
    check(refusedForRoom(rest), "covers: the rest of a batch is refused: " + rest.error.toStdString());
    same(before, stick.contents(), "covers: refused");
}

// A save that did not finish has its note on the stick. The next one, refused
// or gone back whole, leaves it there: its backup is still what to undo from.
void earlierNote()
{
    Stick stick("earlier-note");
    const std::vector<std::string> earlier{"20261224T101010-sync"};
    fs::create_directories(pathFromUtf8(stick.backups()));
    check(backup::noteSaveInProgress(stick.backups(), earlier), "earlier note: written");
    stick.leave(1536 * Kib);
    const auto full = save(stick, rating(stick));
    check(refusedForRoom(full), "earlier note: refused");
    check(backup::interruptedSaveRecords(stick.backups()) == earlier, "earlier note: a refused save leaves it");

    stick.makeRoom();
    check(backup::noteSaveInProgress(stick.backups(), earlier), "earlier note: written again");
    const auto failed = save(stick, {std::make_shared<WriteFiles>(std::vector<std::string>{pathToUtf8(stick.pioneer / "MYSETTING.DAT")},
                                                                  [] { return ChangeOutcome::failure(QStringLiteral("made to fail")); })});
    check(!failed.error.isEmpty() && failed.rolledBack, "earlier note: a save fails and goes back whole");
    check(backup::interruptedSaveRecords(stick.backups()) == earlier, "earlier note: and leaves it too");
}

void cannotBeMeasured()
{
    Stick stick("cannot-measure");
    const auto before = stick.contents();
    backup::setFreeBytesMeterForTesting([](const fs::path &) { return std::optional<std::uint64_t>(); });
    const auto saved = save(stick, rating(stick));
    check(saved.error.isEmpty() && stick.contents() != before,
          "can't be measured: the save goes on: " + saved.error.toStdString());
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "can't be measured: the undo too: " + undone.error.toStdString());
    same(before, stick.contents(), "can't be measured: undone");
}

// Cancelled before its first change, a save leaves the stick as it was, a
// record of the last import that is not level included.
void cancelledBeforeTheFirst()
{
    Stick stick("cancelled");
    stick.setImportCounter(7);
    const auto before = stick.contents();
    application::CancellationToken token;
    token.cancel();
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
    ctx.setMeasuredSpaceForTesting({});
    const SaveLoopResult result = runSaveLoop(rating(stick), ctx);
    check(result.cancelled && result.error.isEmpty() && result.appliedIds.isEmpty() && result.backups.empty(),
          "cancelled: nothing of it ran: " + result.error.toStdString());
    same(before, stick.contents(), "cancelled");
    check(stick.records() == 0, "cancelled: no backup of it is left");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "cancelled: no note of an unfinished save");
}

// All records of a save are looked at before the first is put back: after it,
// what it replaced takes room as well.
void undoOfTwoRecords()
{
    Stick stick("undo-two");
    std::vector<std::string> files;
    for (const char *name : {"ONE.BIN", "TWO.BIN"}) {
        files.push_back(pathToUtf8(stick.pioneer / name));
        std::ofstream(pathFromUtf8(files.back()), std::ios::binary) << testing::incompressible(2 * Mib);
    }
    const auto before = stick.contents();
    const auto saved = save(stick, {std::make_shared<WriteFiles>(files)});
    check(saved.error.isEmpty() && saved.backups.size() == 2, "undo of two: saved: " + saved.error.toStdString());
    for (const std::string &file : files) {
        std::ofstream(pathFromUtf8(file), std::ios::binary) << testing::incompressible(2 * Mib, 7);
    }
    const auto after = stick.contents();
    const int records = stick.records();
    stick.leave(6 * Mib);
    const auto full = undo(stick, saved);
    std::cout << "  undo-two says: " << full.error.toStdString() << "\n";
    check(has(full.error.toStdString(), "not enough space on the stick") && has(full.error.toStdString(), "Undo Last Save again"),
          "undo of two: refused, and says what next");
    check(stick.records() == records, "undo of two: before the first is put back");
    same(after, stick.contents(), "undo of two: refused");
    stick.makeRoom();
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "undo of two: undone once there is room: " + undone.error.toStdString());
    same(before, stick.contents(), "undo of two: undone");
}

// A library that can't be put back is named, the backup stays, and Undo makes
// it whole. A folder in the way of export.pdb stands for the full stick.
void notPutBack()
{
    Stick stick("not-put-back");
    const auto before = stick.contents();
    const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
    const auto saved = save(stick, {std::make_shared<WriteFiles>(std::vector<std::string>{pathToUtf8(pdb)}, [&] {
                                std::error_code ec;
                                fs::remove(pdb, ec);
                                fs::create_directories(pdb / "in the way", ec);
                                return ChangeOutcome::failure(QStringLiteral("made to fail"));
                            })});
    const std::string error = saved.error.toStdString();
    std::cout << "  not-put-back says: " << error << "\n";
    check(has(error, "DeviceLibrary may still hold what this save wrote"), "not put back: the library is named");
    check(!has(error, "OneLibrary") && !has(error, "Engine") && !has(error, "export.pdb"), "not put back: and no other, nor a file");
    check(has(error, "The backup is kept") && has(error, "Undo Last Save") && has(error, "Don't save again before that"),
          "not put back: says what next");
    check(!saved.rolledBack && saved.backups.size() == 1 && stick.records() == 1, "not put back: the backup is kept");
    check(backup::interruptedSaveRecords(stick.backups()).size() == 1, "not put back: and noted on the stick");
    std::error_code ec;
    fs::remove_all(pdb, ec);
    const auto undone = undo(stick, saved);
    check(undone.error.isEmpty(), "not put back: Undo ends well: " + undone.error.toStdString());
    same(before, stick.contents(), "not put back: undone");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: full_stick_save_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 2;
    }
    fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "full_stick_save_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const std::vector<std::pair<const char *, std::function<void()>>> cases{
        {"a rating in three libraries is refused", [] { refused("rating", rating, false, 1536 * Kib); }},
        {"a playlist edit is refused", [] { refused("playlist", playlistAdd, true, 1536 * Kib); }},
        // Twice the largest file fits; OneLibrary's log of up to 4 MB does not.
        {"a small OneLibrary's log is counted", [] { refused("small-onelibrary", rating, false, 3584 * Kib); }},
        {"a save that fits goes on", fits},
        {"cues of many OneLibrary tracks", manyOneLibraryTracks},
        {"a second row of the file", secondRowOfAFile},
        {"the import record is not level", importRecordNotLevel},
        {"a sync counts export.pdb", syncCountsExportPdb},
        {"covers and the rest of a batch", covers},
        {"an earlier save's note stays", earlierNote},
        {"room that can't be measured", cannotBeMeasured},
        {"cancelled before its first change", cancelledBeforeTheFirst},
        {"an undo of two records", undoOfTwoRecords},
        {"a library that can't be put back", notPutBack},
    };
    for (const auto &[name, run] : cases) {
        const int before = failures;
        run();
        std::cout << (failures == before ? "OK      " : "FAILED  ") << name << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
