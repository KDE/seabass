// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Saves on a stick that is nearly full (#470): nothing of the stick changes
// unless all of it can be put back, and what a stick filled up in the middle
// of a save leaves half done is made whole again once there is room.
//
//   full_stick_save_test <tests/fixtures/one_stick_two_catalogs> [<tests/fixtures/anonymized_library>]
//
// With the second fixture, the one the rig's small stick is made from, it
// also measures how little room the rig's save goes through with.
//
// FULL_STICK_CASE=<name> runs that case alone.
//
// In ctest the full stick is made up: the space Seabass measures and the
// flush of each durable write go by a capacity set here. That does not show
// how a real file system fails SQLite's own writes and the backup archive's,
// which land here whatever they take. full_stick_save_docker.sh runs the same
// cases on a small file system of their own, FULL_STICK_ROOT, with nothing
// made up. Large clusters are made up in manyFiles(), and real where
// FULL_STICK_ROOT is an exFAT or FAT file system that has them.
//
// With real clusters of 128 KB the four filled-* cases can't be set up: the
// save either changes nothing or completes, never half. They fail and say so
// in those words; that is this fixture's size, not a fault of the save.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/statvfs.h>
#endif

#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/engine_playlist_changes.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "gui/edit/changes/restore_analysis_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "storageprobe/disk_space.hpp"

#include "fixture_copy.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"
// After the rest: sqlcipher_dyn.hpp has constants sqlite3.h would replace.
#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace backup = infrastructure::backup;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

fs::path fixture;
fs::path rigFixture;  // empty when not given
// Where the sticks are: a file system of their own, or a scratch folder.
fs::path sticks;
bool realFileSystem = false;

constexpr std::uint64_t Block = 4096;
// What a file of the stick takes is a multiple of this. That of the file
// system where it is a real one.
std::uint64_t cluster = Block;
constexpr std::uint64_t Kib = 1024;
constexpr std::uint64_t Mib = 1024 * Kib;
// Enough for SQLite's journal, for no whole database of the fixture.
constexpr std::uint64_t ForAJournalOnly = 100 * Kib;
const char *const Ballast = "ballast.bin";
const QStringList AllThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

bool isUnder(const fs::path &path, const fs::path &folder)
{
    return application::pathIsAtOrUnder(pathToUtf8(path), pathToUtf8(folder));
}

std::uint64_t wholeClusters(std::uint64_t bytes)
{
    return (bytes + cluster - 1) / cluster * cluster;
}

// Room left beside what is counted: folders, the lock and a journal take at
// least a cluster each, so where clusters are large bytes alone fall short.
std::uint64_t beside(std::uint64_t bytes, std::uint64_t clusters = 10)
{
    return std::max(bytes, clusters * cluster);
}

// What the made-up stick takes, in whole clusters.
std::uint64_t usedBytes(const fs::path &root)
{
    std::uint64_t used = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        const std::uintmax_t size = it->is_regular_file(entryEc) ? it->file_size(entryEc) : 0;
        used += entryEc ? 0 : wholeClusters(static_cast<std::uint64_t>(size));
    }
    return used;
}

struct Stick
{
    fs::path root, pioneer, engine;
    std::string file;
    // Made up; atomic, as a save's own thread asks.
    std::atomic<std::uint64_t> capacity{std::uint64_t{1} << 40};

    // `rigs`: the rig's libraries instead.
    explicit Stick(const std::string &name, bool rigs = false)
        : root(sticks / name), pioneer(root / "PIONEER"), engine(root / "Engine Library")
    {
        const fs::path &from = rigs ? rigFixture : fixture;
        std::error_code ec;
        fs::remove_all(root, ec);
        testing::copyPioneerFixture(from / "rekordbox", pioneer, ec);
        check(!ec, name + ": the rekordbox side copies: " + ec.message());
        fs::copy(from / "engine", engine, fs::copy_options::recursive, ec);
        check(!ec, name + ": the Engine side copies: " + ec.message());
        if (!rigs) {
            file = fileInAllThree();
        }
        // Undo leaves the import counter where a save put it: level before, as
        // the rig's small stick is too.
        const auto counters = infrastructure::engine::readRekordboxImportState(pathToUtf8(engine), pathToUtf8(pioneer));
        std::string error;
        check(counters.error.empty()
                  && infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(engine), counters.librarySequence, &error),
              name + ": the import counter is level: " + counters.error + error);
        if (!realFileSystem) {
            backup::spaceMeterForTesting() = [this](const fs::path &path, std::error_code &) {
                backup::SpaceFigures figures;
                figures.filesystemBytes = isUnder(path, root) ? freeBytes() : std::uint64_t{1} << 40;
                return std::optional<backup::SpaceFigures>(figures);
            };
            // Asked once the bytes are in the file: over the capacity, they
            // did not fit.
            infrastructure::setDurableStepFailureForTests([this](const std::string &path, infrastructure::DurableStep step) {
                return step == infrastructure::DurableStep::Flush && isUnder(pathFromUtf8(path), root)
                        && usedBytes(root) > capacity
                    ? ENOSPC
                    : 0;
            });
        }
    }
    ~Stick()
    {
        backup::spaceMeterForTesting() = {};
        infrastructure::setDurableStepFailureForTests({});
        backup::FilesystemBackupStore::setRoomForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Stick(const Stick &) = delete;
    Stick &operator=(const Stick &) = delete;

    std::uint64_t freeBytes() const
    {
        if (realFileSystem) {
            std::error_code ec;
            const fs::space_info space = storageprobe::diskSpace(root, ec);
            return ec ? 0 : space.available;
        }
        const std::uint64_t used = usedBytes(root);
        return used >= capacity ? 0 : capacity - used;
    }
    // In whole clusters, which is all a stick has: the fewest that hold it.
    void leave(std::uint64_t bytes)
    {
        const std::uint64_t wanted = wholeClusters(bytes);
        if (!realFileSystem) {
            capacity = usedBytes(root) + wanted;
            backup::FilesystemBackupStore::setRoomForTesting(freeBytes());
            return;
        }
        std::error_code ec;
        fs::remove(root / Ballast, ec);
        const std::string block(cluster, 'b');
        std::ofstream out(root / Ballast, std::ios::binary);
        for (std::uint64_t left = freeBytes(); left >= wanted + cluster; left -= cluster) {
            out.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
        out.close();
        const std::uint64_t left = freeBytes();
        check(left < wanted + cluster, "the stick is as full as the case wants it: " + std::to_string(left) + " and not "
                  + std::to_string(wanted) + " bytes free");
    }
    void makeRoom()
    {
        std::error_code ec;
        fs::remove(root / Ballast, ec);
        if (!realFileSystem) {
            capacity = std::uint64_t{1} << 40;
        }
        backup::FilesystemBackupStore::setRoomForTesting({});
        check(freeBytes() > 8 * Mib, "there is room again");
    }

    QString pioneerQ() const { return pathToQString(pioneer); }
    QString engineQ() const { return pathToQString(engine); }
    std::string backups() const { return backup::backupDirForStickRoot(pathToUtf8(root)); }

    std::uint64_t backupBytes() const { return usedBytes(pathFromUtf8(backups())); }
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
                if (entry.is_regular_file() && !name.ends_with("-shm")
                    && !(name.ends_with("-wal") && entry.file_size() == 0)) {
                    out[name] = testing::fileBytes(entry.path());
                }
            }
        }
        return out;
    }

    // One track the three libraries list: the fixture's Engine side names
    // other files, so one of its rows is pointed at a rekordbox file.
    domain::Track rekordboxTrack;
    std::string fileInAllThree()
    {
        infrastructure::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(pioneer));
        std::map<std::string, int> inOneLibrary;
        for (const auto &track : application::ScanLibrary(oneLibrary).execute()) {
            ++inOneLibrary[application::normalizedPathKey(track.filePath)];
        }
        infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(pioneer));
        const auto tracks = application::ScanLibrary(rekordbox).execute();
        std::map<std::string, int> inRekordbox;
        for (const auto &track : tracks) {
            ++inRekordbox[application::normalizedPathKey(track.filePath)];
        }
        const std::string db = pathToUtf8(engine / "Database2" / "m.db");
        for (const auto &track : tracks) {
            const std::string key = application::normalizedPathKey(track.filePath);
            const std::string relative = pathToGenericUtf8(pathFromUtf8(track.filePath).lexically_relative(engine));
            if (track.filePath.empty() || track.cues.empty() || inRekordbox[key] != 1 || inOneLibrary[key] != 1
                || relative.find('\'') != std::string::npos) {
                continue;
            }
            const std::string name = pathToUtf8(pathFromUtf8(track.filePath).filename());
            check(testing::sqlExec(db, "UPDATE Track SET path = '" + relative + "', filename = '" + name
                                           + "' WHERE id = (SELECT MIN(id) FROM Track);"),
                  "an Engine row names the file");
            rekordboxTrack = track;
            return track.filePath;
        }
        check(false, "the fixture has a track with cues that both rekordbox libraries list once");
        return {};
    }
};

using Make = std::function<std::unique_ptr<PendingChange>(const Stick &)>;

std::unique_ptr<PendingChange> rating(const Stick &stick)
{
    // Another value than the track has, whatever that is.
    const int stars = stick.rekordboxTrack.rating.value_or(0) == 4 ? 2 : 4;
    return std::make_unique<TrackFieldEditChange>(stick.pioneerQ(), stick.engineQ(), stick.file, "T",
                                                  TrackFieldValue{TrackField::Rating, stars, {}},
                                                  findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file));
}

// Into a playlist all three libraries have (withPlaylist()).
const char *const Playlist = "Full Stick";
std::unique_ptr<PendingChange> playlistAdd(const Stick &stick)
{
    return std::make_unique<AddToPlaylistChange>(stick.pioneerQ(), stick.engineQ(), Playlist, stick.file,
                                                 QStringLiteral("T"), AllThree);
}

std::unique_ptr<PendingChange> align(const Stick &stick)
{
    std::vector<domain::CuePoint> cues = stick.rekordboxTrack.cues;
    for (domain::CuePoint &cue : cues) {
        cue.positionMs += 5.0;
        cue.loopEndMs += cue.isLoop ? 5.0 : 0.0;
    }
    return std::make_unique<AlignCuesChange>(stick.pioneerQ(), stick.rekordboxTrack, cues, 0.0,
                                             static_cast<int>(cues.size()));
}

// Something else fills the stick in the middle of a save: a change of the
// same editor that only does that, once.
class FillStick : public PendingChange
{
public:
    FillStick(Stick &stick, QString owner) : m_stick(stick), m_owner(std::move(owner)) {}
    QString id() const override { return QStringLiteral("test:fill"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("fill the stick"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override
    {
        if (!std::exchange(m_filled, true)) {
            m_stick.leave(ForAJournalOnly);
        }
        return ChangeOutcome::success();
    }

private:
    Stick &m_stick;
    QString m_owner;
    bool m_filled = false;
};

// Writes a file no database is among.
class WriteSettings : public PendingChange
{
public:
    explicit WriteSettings(std::string file) : m_file(std::move(file)) {}
    QString id() const override { return QStringLiteral("test:settings"); }
    QString description() const override { return QStringLiteral("write a setting"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_file, "full-stick-test"}}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        ctx.backupOnce(m_file, "full-stick-test");
        return infrastructure::writeFileDurablyAtomic(m_file, "changed\n") ? ChangeOutcome::success()
                                                                           : ChangeOutcome::failure(QStringLiteral("not written"));
    }

private:
    std::string m_file;
};

// The rest of a cancelled batch: the change that declared the Engine database
// for all of them is on the stick already, and this one declares nothing.
class RestOfABatch : public CreateEnginePlaylistChange
{
public:
    using CreateEnginePlaylistChange::CreateEnginePlaylistChange;
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
};

// The stick's edit session, as a page has it.
struct Editing
{
    EditSessionRegistry registry;
    LibraryEditSession *session = nullptr;
    QSignalSpy finished;

    Editing(const Stick &stick, const std::string &name)
        : registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(testing::scratchRoot() / "full_stick_save_locks"
                                                                                     / name)),
          session(registry.openSession(QStringLiteral("lib-") + QString::fromStdString(name), QStringLiteral("FULL"),
                                       stick.pioneerQ(), stick.engineQ())),
          finished(session, &LibraryEditSession::saveFinished)
    {
    }
    // What the save, or the undo, said went wrong.
    std::string ended()
    {
        if (finished.isEmpty() && !finished.wait(tests::HangLimitMs)) {
            return "(not finished)";
        }
        return finished.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().toStdString();
    }
    // Neither starts with nothing to do, and then says nothing either: told
    // here, not waited for.
    std::string save()
    {
        if (session->pendingCount() == 0) {
            return "(nothing staged to save)";
        }
        session->save();
        return ended();
    }
    // Answers yes when it asks first, as it does after a save that stopped
    // halfway.
    std::string undo()
    {
        if (!session->canUndo()) {
            return "(no undo is offered)";
        }
        session->undoLastSave();
        const std::string error = ended();
        if (session->lastSummary().value(QStringLiteral("undoQuestion")).toString().isEmpty()) {
            return error;
        }
        std::cout << "  Undo asks: " << error << "\n";
        session->undoLastSaveOverAsked();
        return ended();
    }
};

// Saved as a page does, which ends with the note of the save gone: left there,
// it reads as a save that did not finish.
void withPlaylist(const Stick &stick)
{
    Editing editing(stick, pathToUtf8(stick.root.filename()) + "-playlist");
    check(editing.session->stage(std::make_unique<CreatePlaylistChange>(stick.pioneerQ(), stick.engineQ(), Playlist, AllThree)),
          "the playlist is staged");
    const std::string error = editing.save();
    check(error.empty(), "the playlist is made: " + error);
}

void same(const std::map<std::string, std::string> &before, const std::map<std::string, std::string> &after,
          const std::string &what)
{
    for (const auto &[name, bytes] : before) {
        check(after.count(name) && after.at(name) == bytes, what + ": " + name + " byte for byte");
    }
    for (const auto &[name, bytes] : after) {
        check(before.count(name), what + ": " + name + " was not there before");
    }
}

bool has(const std::string &text, const char *part)
{
    return text.find(part) != std::string::npos;
}

// What the backup of that save takes on the stick.
std::uint64_t backupBytesOf(const Make &make, bool playlist)
{
    Stick stick("measure");
    if (playlist) {
        withPlaylist(stick);
    }
    const std::uint64_t before = stick.backupBytes();
    Editing editing(stick, "measure");
    check(editing.session->stage(make(stick)), "measured: staged");
    const std::string error = editing.save();
    check(error.empty(), "measured: saved with room: " + error);
    return stick.backupBytes() - before;
}

// What the look at the room asks for that save, for the files it declares.
std::uint64_t neededFor(const Make &make)
{
    Stick stick("needed");
    withPlaylist(stick);
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
    return SaveContext::roomToPutBack(make(stick)->filesToBackup(ctx));
}

// Refused with nothing written; with room the same edits save, and undo.
void refused(const std::string &name, const Make &make, bool playlist, std::uint64_t room,
             const std::vector<const char *> &says)
{
    Stick stick(name);
    if (playlist) {
        withPlaylist(stick);
    }
    const auto before = stick.contents();
    const int records = stick.records();
    Editing editing(stick, name);
    check(editing.session->stage(make(stick)), name + ": staged");
    stick.leave(room);
    const std::string error = editing.save();
    std::cout << "  " << name << " says: " << error << "\n";
    for (const char *part : says) {
        check(has(error, part), name + ": says \"" + part + "\"");
    }
    same(before, stick.contents(), name + ": refused");
    check(editing.session->pendingCount() == 1, name + ": the edit stays staged");
    check(editing.session->lastSummary().value(QStringLiteral("noRoom")).toBool(), name + ": said as a lack of room");
    check(stick.records() == records, name + ": no backup of it is left");
    check(!editing.session->interruptedSave() && !editing.session->canUndo(), name + ": nothing to undo is offered");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), name + ": no note of an unfinished save");

    stick.makeRoom();
    const std::string again = editing.save();
    check(again.empty() && editing.session->pendingCount() == 0, name + ": saved once there is room: " + again);
    check(stick.contents() != before, name + ": and the edit is on the stick");
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": Undo ends well: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// The stick fills up between the check and the last write: the databases
// written in place do not fit back. Said so, the backup kept; whole again
// after room is made, by either way.
void filledMeanwhile(const std::string &name, const Make &make, bool playlist, bool carryOn)
{
    Stick stick(name);
    if (playlist) {
        withPlaylist(stick);
    }
    const auto before = stick.contents();
    const int records = stick.records();
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [name](const QString &) { return EditSessionRegistry::ProbedIdentity{QString::fromStdString("uuid-" + name), true}; });
    {
        Editing editing(stick, name);
        auto edit = make(stick);
        const QString owner = edit->owner();
        check(editing.session->stage(std::make_unique<FillStick>(stick, owner)), name + ": the filling is staged");
        check(editing.session->stage(std::move(edit)), name + ": staged");
        const std::string error = editing.save();
        std::cout << "  " << name << " says: " << error << "\n";
        const auto after = stick.contents();
        std::string changed;
        for (const auto &[file, bytes] : before) {
            changed += after.count(file) && after.at(file) == bytes ? "" : " " + file;
        }
        std::cout << "  " << name << " left changed:" << changed << "\n";
        if (cluster > 32 * Kib && (error.empty() || changed.empty())) {
            check(false, name + ": can't be set up with clusters of " + std::to_string(cluster / Kib)
                      + " KB: the save either changes nothing or completes");
            EditSessionRegistry::setStickIdentityProbeForTesting({});
            return;
        }
        check(!editing.session->lastSummary().value(QStringLiteral("noRoom")).toBool(),
              name + ": not said as a save that wrote nothing");
        check(has(error, "has some room free"), name + ": says that putting it back takes room");
        check(has(error, "Don't save again before that"), name + ": says not to save on top of it");
        check(!changed.empty(), name + ": the save is left half done, or the case shows nothing");
        check(has(error, "may still hold what this save wrote"), name + ": says which library is not as before");
        check(has(error, "Engine") == has(changed, "m.db"), name + ": Engine is named when it is one");
        check(has(error, "The backup is kept") && stick.records() > records, name + ": the backup is kept, and said");
        check(editing.session->pendingCount() == 2 && editing.session->interruptedSave(), name + ": still staged, and to put back");

        if (carryOn) {
            stick.makeRoom();
            editing.session->confirmCarryOn();
            const std::string saved = editing.save();
            check(saved.empty() && editing.session->pendingCount() == 0, name + ": Carry On saves it: " + saved);
            check(stick.contents() != before, name + ": and the edit is on the stick");
        } else {
            editing.session->discard();
            const std::string full = editing.undo();
            std::cout << "  " << name << " undone on the full stick says: " << full << "\n";
            check(!full.empty(), name + ": Undo on the full stick says it cannot");
            same(after, stick.contents(), name + ": and changes nothing");
            stick.makeRoom();
        }
        const std::string undone = editing.undo();
        check(undone.empty(), name + ": Undo ends well once there is room: " + undone);
        same(before, stick.contents(), name + ": put back");
    }
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

// With room for the backup, for putting it back, and a little for what the save
// writes beside them, it goes through, and its undo as well.
void enoughRoom(const std::string &name, const Make &make)
{
    const std::uint64_t room = backupBytesOf(make, false) + neededFor(make) + beside(256 * Kib);
    Stick stick(name);
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stage(make(stick)), name + ": staged");
    stick.leave(room);
    const std::string error = editing.save();
    check(error.empty() && editing.session->pendingCount() == 0, name + ": saved: " + error);
    check(stick.contents() != before, name + ": and the edit is on the stick");
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone on the same stick: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// Exactly what putting it back could need is enough, one byte less is not.
// Worked out here from the files, so that asking for less shows.
void boundary(std::uint64_t missing)
{
    const std::string name = missing == 0 ? "just-enough" : "one-byte-short";
    Stick stick(name);
    const auto before = stick.contents();
    std::uint64_t needed = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        std::set<fs::path> files{stick.engine / "Database2" / "m.db"};
        for (const BackupTarget &target : rating(stick)->filesToBackup(ctx)) {
            files.insert(pathFromUtf8(target.file).lexically_normal());
        }
        // Each may grow by 64 KB of pages, in clusters of whatever size asks
        // for the most.
        std::uint64_t largest = 0;
        std::uint64_t growth = 0;
        for (std::uint64_t unit = 512; unit <= 128 * Kib; unit *= 2) {
            std::uint64_t sum = 0;
            for (const fs::path &file : files) {
                check(file.extension() == ".db" || file.extension() == ".pdb", name + ": a rating writes databases alone");
                const std::uint64_t size = fs::file_size(file);
                largest = std::max(largest, size);
                sum += ((size + 64 * Kib + unit - 1) / unit - (size + unit - 1) / unit) * unit;
            }
            growth = std::max(growth, sum);
        }
        // OneLibrary's log: 1000 pages before SQLite folds it, and the last
        // commit's.
        const std::uint64_t log = (1000 + 64) * (4096 + 24);
        check(files.contains((stick.pioneer / "rekordbox" / "exportLibrary.db").lexically_normal()) && log > largest,
              name + ": a rating writes OneLibrary, a small one");
        needed = log + largest + growth + Mib;
    }
    // The same answer all through the save, so what the backup takes is no
    // part of it.
    const auto says = [](std::uint64_t bytes) {
        backup::spaceMeterForTesting() = [bytes](const fs::path &, std::error_code &) {
            backup::SpaceFigures figures;
            figures.filesystemBytes = bytes;
            return std::optional<backup::SpaceFigures>(figures);
        };
    };
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": staged");
    says(needed - missing);
    const std::string error = editing.save();
    if (missing != 0) {
        check(has(error, "not enough room on the stick"), name + ": refused: " + error);
        same(before, stick.contents(), name + ": refused");
        check(editing.session->pendingCount() == 1, name + ": the edit stays staged");
        return;
    }
    check(error.empty() && stick.contents() != before, name + ": saved: " + error);
    says(std::uint64_t{1} << 40);
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// A save that fits is not refused: the reserve the stick should keep is no
// reason, nor is a save that writes no database held to a database's need.
void fits()
{
    {
        const std::uint64_t record = backupBytesOf(rating, false);
        Stick stick("fits");
        const auto before = stick.contents();
        Editing editing(stick, "fits");
        check(editing.session->stage(rating(stick)), "fits: staged");
        stick.leave(record + 7 * Mib);
        const std::string error = editing.save();
        check(error.empty(), "fits: saved: " + error);
        const std::string undone = editing.undo();
        check(undone.empty(), "fits: undone on the same stick: " + undone);
        same(before, stick.contents(), "fits: undone");
    }
    Stick stick("no-database");
    const std::string file = pathToUtf8(stick.pioneer / "MYSETTING.DAT");
    Editing editing(stick, "no-database");
    check(editing.session->stage(std::make_unique<WriteSettings>(file)), "no database: staged");
    stick.leave(beside(ForAJournalOnly));
    const std::string error = editing.save();
    check(error.empty() && testing::fileBytes(pathFromUtf8(file)) == "changed\n", "no database: saved: " + error);
}

std::unique_ptr<PendingChange> settings(const Stick &stick)
{
    return std::make_unique<WriteSettings>(pathToUtf8(stick.pioneer / "MYSETTING.DAT"));
}

// The way out every refused save names has to work on a stick with nothing
// free (#471): what no library names goes, though not even the copy of the
// list of files waiting to be deleted fits.
void freeUpSpaceAtZero()
{
    Stick stick("free-up");
    infrastructure::cleanup::PendingDeletionManifest list(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root));
    std::vector<infrastructure::cleanup::PendingDeletion> files;
    const auto plant = [&](const fs::path &file) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << std::string(Mib, 'a');
        infrastructure::cleanup::PendingDeletion entry;
        entry.format = "rekordbox";
        entry.filePath = pathToUtf8(file);
        entry.title = "Left Behind";
        entry.fileSizeBytes = Mib;
        list.append(entry);
        files.push_back(entry);
    };
    const fs::path one = stick.root / "Contents" / "orphan one.mp3";
    const fs::path two = stick.root / "Contents" / "orphan two.mp3";
    const fs::path used = pathFromUtf8(stick.file);
    plant(one);
    plant(used);
    plant(two);
    const auto before = stick.contents();
    Editing editing(stick, "free-up");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)), "free up: staged");
    stick.leave(0);
    const std::string error = editing.save();
    const std::string notes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  free up: error \"" << error << "\", notes \"" << notes << "\"\n";
    check(error.empty() && editing.session->pendingCount() == 0, "free up: saved with nothing free: " + error);
    check(!fs::exists(one) && !fs::exists(two), "free up: the files no library names are gone");
    check(fs::exists(used), "free up: the file a track uses is there");
    std::vector<infrastructure::cleanup::PendingDeletion> left;
    check(list.readAll(left) && left.size() == 1 && left.front().filePath == stick.file,
          "free up: the list names the file that stayed, and no other");
    same(before, stick.contents(), "free up");
    check(has(notes, "no room for a copy"), "free up: says that it was done without a copy of the lists");
    check(stick.records() == 0, "free up: no half made backup is left");
    check(!editing.session->canUndo() && !editing.session->interruptedSave(), "free up: nothing to undo is offered");
    check(!fs::exists(backup::interruptedSaveNote(stick.backups())), "free up: no note of an unfinished save");
}

// The same for the backups of earlier saves.
void oldBackupsAtZero()
{
    Stick stick("old-backups");
    withPlaylist(stick);
    std::vector<std::string> ids;
    for (const auto &entry : fs::directory_iterator(pathFromUtf8(stick.backups()))) {
        if (entry.is_directory()) {
            ids.push_back(pathToUtf8(entry.path().filename()));
        }
    }
    check(!ids.empty(), "old backups: there is one");
    const auto before = stick.contents();
    Editing editing(stick, "old-backups");
    check(editing.session->stage(std::make_unique<PruneStaleBackupsChange>(stick.pioneerQ(), ids, stick.backupBytes(),
                                                                           std::set<std::string>{})),
          "old backups: staged");
    stick.leave(0);
    const std::string error = editing.save();
    check(error.empty() && editing.session->pendingCount() == 0, "old backups: saved with nothing free: " + error);
    for (const std::string &id : ids) {
        check(!fs::exists(pathFromUtf8(stick.backups()) / pathFromUtf8(id)), "old backups: gone: " + id);
    }
    same(before, stick.contents(), "old backups");
}

// And for the kept original analyses, whose records are what a copy would
// have held.
void keptAnalysesAtZero()
{
    const std::string name = "kept-analyses";
    Stick stick(name);
    const fs::path folder = infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
    fs::create_directories(folder);
    const fs::path kept = folder / "k1.tsv.gz";
    const fs::path record = folder / "k1.seabass.tsv";
    std::ofstream(kept, std::ios::binary) << "entry";
    std::ofstream(record, std::ios::binary) << "record";
    KeptAnalysisToRemove entry;
    entry.kind = QStringLiteral("rekordbox");
    entry.info.file = pathToUtf8(kept);
    entry.info.record = pathToUtf8(record);
    entry.info.bytes = 11;
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stage(std::make_unique<RemoveKeptAnalysisChange>(stick.pioneerQ(), QString(),
                                                                            std::vector<KeptAnalysisToRemove>{entry})),
          name + ": staged");
    stick.leave(0);
    const std::string error = editing.save();
    check(error.empty() && editing.session->pendingCount() == 0, name + ": saved with nothing free: " + error);
    check(!fs::exists(kept) && !fs::exists(record), name + ": the kept analysis and its record are gone");
    check(!editing.session->canUndo() && !editing.session->interruptedSave(), name + ": nothing to undo is offered");
    same(before, stick.contents(), name);
}

// A file of 1 MB no library names, on the stick's list of files to delete.
infrastructure::cleanup::PendingDeletion orphan(const Stick &stick, const std::string &name)
{
    const fs::path file = stick.root / "Contents" / name;
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << std::string(Mib, 'a');
    infrastructure::cleanup::PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = pathToUtf8(file);
    entry.title = "Left Behind";
    entry.fileSizeBytes = Mib;
    infrastructure::cleanup::PendingDeletionManifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root))
        .append(entry);
    return entry;
}

// The file a track uses, on that list: Free Up Space leaves it.
infrastructure::cleanup::PendingDeletion usedFile(const Stick &stick)
{
    fs::create_directories(pathFromUtf8(stick.file).parent_path());
    std::ofstream(pathFromUtf8(stick.file), std::ios::binary) << std::string(Mib, 'a');
    infrastructure::cleanup::PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = stick.file;
    entry.fileSizeBytes = Mib;
    infrastructure::cleanup::PendingDeletionManifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root))
        .append(entry);
    return entry;
}

using Orphans = std::vector<infrastructure::cleanup::PendingDeletion>;

bool isThere(const infrastructure::cleanup::PendingDeletion &entry)
{
    return fs::exists(pathFromUtf8(entry.filePath));
}

// Fails after what was staged before it, and needs no undo copy either.
class FailsLast : public PendingChange
{
public:
    explicit FailsLast(QString owner) : m_owner(std::move(owner)) {}
    QString id() const override { return QStringLiteral("test:fails-last"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("fail"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    bool savesWithoutUndoCopy() const override { return true; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::failure(QStringLiteral("the test's failure")); }

private:
    QString m_owner;
};

// Undo Last Save after Free Up Space without a copy: there is none for it,
// and an earlier save's is not offered in its place (#471).
void earlierSaveAtZero()
{
    const std::string name = "earlier-save";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto nothingOffered = [&name](const LibraryEditSession *session, const std::string &when) {
        check(!session->canUndo() && !session->interruptedSave(), name + ": no undo is offered " + when);
    };
    {
        Editing editing(stick, name);
        check(editing.session->stage(rating(stick)), name + ": the rating is staged");
        const std::string first = editing.save();
        check(first.empty() && editing.session->canUndo(), name + ": the earlier save can be undone: " + first);
        check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)), name + ": staged");
        stick.leave(0);
        const std::string error = editing.save();
        check(error.empty() && !isThere(files.front()), name + ": the file is deleted: " + error);
        nothingOffered(editing.session, "after it");

        editing.session->setStickPresent(false, QStringLiteral("hardware"));
        editing.session->setStickPresent(true, QStringLiteral("hardware"));
        nothingOffered(editing.session, "with the stick put in again");

        const QString library = QStringLiteral("lib-") + QString::fromStdString(name);
        editing.registry.closeSession(library);
        nothingOffered(editing.registry.openSession(library, QStringLiteral("FULL"), stick.pioneerQ(), stick.engineQ()),
                       "on the next page");
    }
    const Editing again(stick, name);
    nothingOffered(again.session, "with Seabass started again");
}

// The same where it does not end well: the file is gone, and what is on the
// stick is no longer what the earlier save left.
void earlierSaveThenFailureAtZero()
{
    const std::string name = "earlier-failure";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    const std::string first = editing.save();
    check(first.empty() && editing.session->canUndo(), name + ": the earlier save can be undone: " + first);
    auto deletes = std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files);
    const QString owner = deletes->owner();
    check(editing.session->stage(std::move(deletes)), name + ": staged");
    check(editing.session->stage(std::make_unique<FailsLast>(owner)), name + ": the failure is staged");
    stick.leave(0);
    const std::string error = editing.save();
    check(has(error, "the test's failure") && !isThere(files.front()), name + ": failed with the file deleted: " + error);
    check(!editing.session->canUndo() && !editing.session->interruptedSave(), name + ": no undo is offered");
}

// An earlier save that never finished is offered by its note on the stick.
// Once Free Up Space without a copy deletes something the note must be gone,
// not only at its end: the stick may be pulled before that. Until then the
// offer stands.
void earlierCutOffAtZero()
{
    const std::string name = "earlier-cut-off";
    Stick stick(name);
    withPlaylist(stick);
    std::vector<std::string> ids;
    for (const auto &entry : fs::directory_iterator(pathFromUtf8(stick.backups()))) {
        if (entry.is_directory()) {
            ids.push_back(pathToUtf8(entry.path().filename()));
        }
    }
    const Orphans files{orphan(stick, "orphan one.mp3"), orphan(stick, "orphan two.mp3")};
    const infrastructure::cleanup::PendingDeletion used = usedFile(stick);
    check(!ids.empty() && backup::noteSaveInProgress(stick.backups(), ids), name + ": the note is written");
    {
        const Editing editing(stick, name);
        check(editing.session->canUndo() && editing.session->interruptedSave(), name + ": the earlier save is offered");
    }
    stick.leave(0);
    // Without the session, which clears the note when the save has ended.
    const auto run = [&](const Orphans &staged, std::function<bool()> stickWentAway) {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        ctx.setStickWentAway(std::move(stickWentAway));
        const std::vector<std::shared_ptr<PendingChange>> changes{
            std::make_shared<DeletePendingFilesChange>(stick.pioneerQ(), staged)};
        return runSaveLoop(changes, ctx).error.toStdString();
    };
    const std::string kept = run({used}, [] { return false; });
    check(kept.empty() && isThere(used), name + ": the file a track uses is left: " + kept);
    check(backup::interruptedSaveRecords(stick.backups()) == ids, name + ": nothing deleted: the earlier save is still offered");

    const std::string pulled = run(files, [&] { return !isThere(files.front()); });
    check(!isThere(files.front()) && isThere(files.back()), name + ": pulled after the first file: " + pulled);
    const Editing again(stick, name);
    check(!again.session->canUndo() && !again.session->interruptedSave(), name + ": no undo is offered afterwards");
}

// Free Up Space without a copy that then has nothing to remove leaves the undo
// of the save before it: an earlier save's (`cutOff` false), and the repair of
// one that never finished. All of its backups, also those that a stick short of
// room lets go of after a save.
void earlierUndoStays(bool cutOff)
{
    const std::string name = cutOff ? "earlier-cut-off-stays" : "earlier-save-stays";
    Stick stick(name);
    const Orphans files{usedFile(stick)};
    const auto before = stick.contents();
    std::vector<std::string> ids;
    // Of two kinds of change, so with a backup each.
    const auto saveTwoKinds = [&](Editing &editing) {
        check(editing.session->stage(rating(stick)), name + ": the rating is staged");
        check(editing.session->stage(std::make_unique<CreatePlaylistChange>(stick.pioneerQ(), stick.engineQ(), Playlist, AllThree)),
              name + ": the playlist is staged");
        const std::string first = editing.save();
        check(first.empty(), name + ": the earlier save is in: " + first);
        check(stick.records() >= 2, name + ": it has more than one backup: " + std::to_string(stick.records()));
    };
    if (cutOff) {
        {
            Editing earlier(stick, name + "-earlier");
            saveTwoKinds(earlier);
        }
        for (const auto &record : backup::FilesystemBackupStore(stick.backups()).list()) {
            ids.push_back(record.id);  // oldest first
        }
        check(backup::noteSaveInProgress(stick.backups(), ids), name + ": the note is written");
    }
    Editing editing(stick, name);
    if (!cutOff) {
        saveTwoKinds(editing);
    }
    check(editing.session->canUndo() && editing.session->interruptedSave() == cutOff, name + ": it can be undone");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)), name + ": staged");
    const int records = stick.records();
    stick.leave(0);
    // As full for the tidying after a save too, which goes by the whole stick.
    SaveContext::setDefaultMeasuredSpaceForTesting(backup::StickSpace{std::uint64_t{32} << 30, 0, 0});
    const std::string error = editing.save();
    SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
    check(stick.records() == records, name + ": every backup is still there: " + std::to_string(stick.records()));
    check(error.empty() && isThere(files.front()),
          name + ": saved without a copy, and nothing removed: " + error);
    check(editing.session->canUndo() && editing.session->interruptedSave() == cutOff, name + ": it can still be undone");
    check(backup::interruptedSaveRecords(stick.backups()) == ids, name + ": the note on the stick is as it was");
    stick.makeRoom();
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// What the page says before Save about the copy, and what Save then does, go
// by one reckoning: said too when a small copy might just have fitted.
void saidBeforeSave()
{
    const std::string name = "said-before";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    Editing editing(stick, name);
    const auto leftOut = [&](const std::string &when) {
        QSignalSpy looked(editing.session, SIGNAL(undoCopyLeftOutChanged()));
        QMetaObject::invokeMethod(editing.session, "lookAtRoomForUndoCopy");
        check(looked.isValid() && (!looked.isEmpty() || looked.wait(tests::HangLimitMs)), name + ": looked at " + when);
        return editing.session->property("undoCopyLeftOut").toBool();
    };
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)), name + ": staged");
    check(!leftOut("with room"), name + ": there is room");
    stick.leave(0);
    check(leftOut("with nothing free"), name + ": no room with nothing free");
    // The session's own measurement is over before the meter is changed.
    QSignalSpy measured(editing.session, &LibraryEditSession::stickSpaceChanged);
    check(editing.session->stickSpaceMeasured() || measured.wait(tests::HangLimitMs), name + ": the stick is measured");
    const backup::SpaceMeter meter = std::exchange(
        backup::spaceMeterForTesting(), [](const fs::path &, std::error_code &) { return std::optional<backup::SpaceFigures>(); });
    check(!leftOut("without a measurement"), name + ": nothing is said when it cannot be measured");
    backup::spaceMeterForTesting() = meter;
    stick.makeRoom();
    stick.leave(500 * Kib);
    check(leftOut("with 500 KB free"), name + ": no room with 500 KB free");
    const int records = stick.records();
    const std::string error = editing.save();
    check(error.empty() && !isThere(files.front()), name + ": saved: " + error);
    check(stick.records() == records && !editing.session->canUndo(), name + ": without a copy, as was said");
    check(has(editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString(), "no room for a copy"),
          name + ": and said again at the end");

    // A save that has to have its copy is not one of these: it is refused.
    stick.makeRoom();
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    stick.leave(0);
    check(!leftOut("with a rating staged"), name + ": not said of an edit");
}

// Done without the copy only where every change of the save can be: with one
// among them that writes something Undo has to bring back, nothing is.
void mixedAtZero()
{
    Stick stick("mixed");
    const fs::path orphan = stick.root / "Contents" / "orphan.mp3";
    fs::create_directories(orphan.parent_path());
    std::ofstream(orphan, std::ios::binary) << std::string(Mib, 'a');
    infrastructure::cleanup::PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = pathToUtf8(orphan);
    infrastructure::cleanup::PendingDeletionManifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root))
        .append(entry);
    const auto before = stick.contents();
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
    std::vector<std::shared_ptr<PendingChange>> changes;
    changes.push_back(std::make_shared<DeletePendingFilesChange>(
        stick.pioneerQ(), std::vector<infrastructure::cleanup::PendingDeletion>{entry}));
    changes.push_back(settings(stick));
    stick.leave(0);
    const auto result = runSaveLoop(changes, ctx);
    check(result.noRoom && has(result.error.toStdString(), "the stick is full"),
          "mixed: refused: " + result.error.toStdString());
    check(fs::exists(orphan) && result.appliedIds.isEmpty(), "mixed: nothing is deleted");
    same(before, stick.contents(), "mixed");
}

// Free Up Space beside another page's staged changes (#471): its Save saves
// its own changes as a part of their own, and the others stay staged.

// Saved as the page whose part it is presses Save: the save takes only that
// page's changes, the part named with the save itself (LibraryEditSession::
// save(part)), so nothing of it outlives the press.
bool startPart(Editing &editing, const QString &owner, const char *how = "save")
{
    return QMetaObject::invokeMethod(editing.session, how, Q_ARG(QString, owner));
}
std::string savePart(Editing &editing, const QString &owner, const std::string &name)
{
    if (editing.session->pendingCount() == 0) {
        return "(nothing staged to save)";
    }
    if (!startPart(editing, owner)) {
        check(false, name + ": the session saves one page's part, named with the save");
        return "(not saved)";
    }
    return editing.ended();
}

// Whether the session says a staged change needs `place`, as Free Up Space's
// rows ask it.
bool stagedNeed(const Editing &editing, const std::string &place)
{
    bool asked = false;
    QMetaObject::invokeMethod(editing.session, "stagedChangeNeeds", Q_RETURN_ARG(bool, asked),
                              Q_ARG(QString, QString::fromStdString(place)));
    return asked;
}

// The ids staged, for what stays.
std::set<QString> stagedIds(const Editing &editing)
{
    std::set<QString> ids;
    for (const auto &change : editing.session->pendingChanges()) {
        ids.insert(change->id());
    }
    return ids;
}

// A rating staged on another page, then nothing free: Free Up Space removes
// what it can without discarding the rating, which saves afterwards, with
// an undo of its own.
void freeUpWithStagedAtZero()
{
    const std::string name = "free-up-staged-zero";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan one.mp3"), orphan(stick, "orphan two.mp3")};
    const auto before = stick.contents();
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString ratingId = edit->id();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    stick.leave(0);
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    std::cout << "  " << name << " says: " << error << "\n";
    check(error.empty(), name + ": Free Up Space saves with nothing free: " + error);
    check(!isThere(files.front()) && !isThere(files.back()), name + ": the files are gone");
    check(stagedIds(editing) == std::set<QString>{ratingId}, name + ": the rating is still staged, and alone");
    same(before, stick.contents(), name + ": the libraries are as they were");

    stick.makeRoom();
    const std::string saved = editing.save();
    check(saved.empty() && editing.session->pendingCount() == 0, name + ": the rating saves afterwards: " + saved);
    check(stick.contents() != before, name + ": and is on the stick");
    check(editing.session->canUndo(), name + ": with an undo of its own");
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// After Free Up Space saved, with an undo copy of its own, the rating staged
// before it saves as staged: not refused, not left alone as changed since.
// That much holds by construction: changed-since goes by a catalog row, and
// Free Up Space writes no row. What the case covers is the bookkeeping of
// the two parts.
void stagedSavesAfterFreeUp()
{
    const std::string name = "staged-after-free-up";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    const int records = stick.records();
    const std::string freed = savePart(editing, FreeUpSpaceOwner, name);
    check(freed.empty() && !isThere(files.front()), name + ": Free Up Space saved: " + freed);
    check(stick.records() > records, name + ": with its undo copy");
    check(editing.session->pendingCount() == 1, name + ": the rating is still staged");
    const std::string saved = editing.save();
    const QVariantMap summary = editing.session->lastSummary();
    check(saved.empty() && editing.session->pendingCount() == 0, name + ": the rating saves: " + saved);
    check(summary.value(QStringLiteral("skipped")).toInt() == 0 && summary.value(QStringLiteral("written")).toInt() == 1,
          name + ": written, not skipped");
    check(editing.session->lastChangedSinceStagedIds().isEmpty(), name + ": nothing said to have changed since staged");
    check(stick.contents() != before, name + ": and the rating is on the stick");
}

// A file a staged change still needs, here the file Library Health's moved
// file repair takes back to its place: neither the page's tick nor the save
// removes it. The save says so; the other file goes.
void freeUpSparesStagedReference()
{
    const std::string name = "free-up-spares-reference";
    Stick stick(name);
    const infrastructure::cleanup::PendingDeletion needed = orphan(stick, "moved away.mp3");
    const infrastructure::cleanup::PendingDeletion loose = orphan(stick, "loose.mp3");
    Editing editing(stick, name);
    domain::MovedFileFinding finding;
    finding.expectedPath = pathToUtf8(stick.root / "Contents" / "where it was.mp3");
    domain::Track file;
    file.filePath = needed.filePath;
    auto repair = std::make_unique<RelocateMovedFileChange>(finding, file, stick.pioneerQ());
    const QString repairId = repair->id();
    check(editing.session->stage(std::move(repair)), name + ": the repair is staged");
    bool asked = false;
    const bool needs = QMetaObject::invokeMethod(editing.session, "stagedChangeNeeds", Q_RETURN_ARG(bool, asked),
                                                 Q_ARG(QString, QString::fromStdString(needed.filePath)));
    check(needs && asked, name + ": the session says the repair needs that file, for the page's tick");
    bool other = true;
    QMetaObject::invokeMethod(editing.session, "stagedChangeNeeds", Q_RETURN_ARG(bool, other),
                              Q_ARG(QString, QString::fromStdString(loose.filePath)));
    check(!other, name + ": and not the other");
    // Staged all the same, as a tick made before the repair was would be.
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), Orphans{needed, loose})),
          name + ": Free Up Space is staged");
    stick.leave(0);
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    const std::string notes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  " << name << " notes: " << notes << "\n";
    check(error.empty(), name + ": saved: " + error);
    check(isThere(needed) && !isThere(loose), name + ": the file the repair needs stays, the other goes");
    check(has(notes, "A change you haven't saved yet needs"), name + ": the summary says why it stayed");
    check(stagedIds(editing) == std::set<QString>{repairId}, name + ": the repair is still staged");
}

// The same for what a staged restore reads from: the kept original analysis
// "Restore original analysis" puts back, and a backup record of the stick
// (no staged change reads one but Undo Last Save, which is staged alone: a
// change of the test's that names one as a place it reads).
class ReadsBackupRecord : public PendingChange
{
public:
    explicit ReadsBackupRecord(QString record) : m_record(std::move(record)) {}
    QString id() const override { return QStringLiteral("restore-test:record"); }
    QString description() const override { return QStringLiteral("restore from a record"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList sourcePaths() const override { return {m_record}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    QString m_record;
};

void freeUpSparesRestoreSource()
{
    const std::string name = "free-up-spares-source";
    Stick stick(name);
    withPlaylist(stick);
    withPlaylist(stick);
    std::vector<std::string> ids;
    for (const auto &record : backup::FilesystemBackupStore(stick.backups()).list()) {
        ids.push_back(record.id);  // oldest first
    }
    check(ids.size() >= 2, name + ": two backups of earlier saves");
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(pathToUtf8(stick.pioneer));
    const std::string key =
        application::normalizedPathKey(application::stickRelativePathOf(stick.file, stickRoot));
    const fs::path kept = pathFromUtf8(keptRekordboxAnalysisFileOf(stickRoot, key));
    const fs::path keptRecord = pathFromUtf8(keptRekordboxRecordFileOf(stickRoot, key));
    fs::create_directories(kept.parent_path());
    std::ofstream(kept, std::ios::binary) << "entry";
    std::ofstream(keptRecord, std::ios::binary) << "record";
    const fs::path other = kept.parent_path() / "other.tsv.gz";
    std::ofstream(other, std::ios::binary) << "other";
    // The player's, which Restore Engine's Analysis puts back.
    const fs::path keptEngine = pathFromUtf8(keptEngineAnalysisFileOf(stickRoot, key));
    fs::create_directories(keptEngine.parent_path());
    std::ofstream(keptEngine, std::ios::binary) << "engine entry";

    Editing editing(stick, name);
    const std::string stickPath = "/" + pathToGenericUtf8(pathFromUtf8(stick.file).lexically_relative(stick.root));
    auto restore = std::make_unique<RestoreAnalysisChange>(
        stick.file, stickPath, pathToQString(stick.root), stick.pioneerQ(), stick.engineQ(),
        std::vector<std::string>{"/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT"}, false, QStringLiteral("T"),
        QStringLiteral("A"), 1);
    const QString restoreId = restore->id();
    check(editing.session->stage(std::move(restore)), name + ": the restore of the analysis is staged");
    bool asked = false;
    QMetaObject::invokeMethod(editing.session, "stagedChangeNeeds", Q_RETURN_ARG(bool, asked),
                              Q_ARG(QString, pathToQString(kept)));
    check(asked, name + ": the session says the restore needs its kept analysis");
    check(stagedNeed(editing, pathToUtf8(keptEngine)), name + ": and the player's kept analysis");
    // Free Up Space removes the kept analyses and old backups ticked before.
    const auto keptEntry = [](const fs::path &file, const fs::path &record, const char *kind = "rekordbox") {
        KeptAnalysisToRemove entry;
        entry.kind = QString::fromLatin1(kind);
        entry.info.file = pathToUtf8(file);
        entry.info.record = record.empty() ? std::string() : pathToUtf8(record);
        entry.info.readable = true;
        entry.info.bytes = 5;
        return entry;
    };
    check(editing.session->stage(std::make_unique<RemoveKeptAnalysisChange>(
              stick.pioneerQ(), stick.engineQ(),
              std::vector<KeptAnalysisToRemove>{keptEntry(kept, keptRecord), keptEntry(keptEngine, {}, "engine"),
                                                keptEntry(other, {})})),
          name + ": the kept analyses are staged");
    stick.leave(0);
    std::string error = savePart(editing, FreeUpSpaceOwner, name);
    std::string notes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  " << name << " kept notes: " << notes << "\n";
    check(error.empty(), name + ": saved: " + error);
    check(fs::exists(kept) && fs::exists(keptRecord) && fs::exists(keptEngine) && !fs::exists(other),
          name + ": the kept analyses the restore needs stay, the other goes");
    check(has(notes, "A change you haven't saved yet needs"), name + ": the summary says why it stayed");
    check(stagedIds(editing) == std::set<QString>{restoreId}, name + ": the restore is still staged");

    // A backup record a staged change reads from.
    editing.session->discard();
    stick.makeRoom();
    const QString record = pathToQString(pathFromUtf8(stick.backups()) / pathFromUtf8(ids.front()));
    check(editing.session->stage(std::make_unique<ReadsBackupRecord>(record)), name + ": the record's restore is staged");
    check(editing.session->stage(std::make_unique<PruneStaleBackupsChange>(
              stick.pioneerQ(), ids, stick.backupBytes(), std::set<std::string>{})),
          name + ": the old backups are staged");
    stick.leave(0);
    error = savePart(editing, FreeUpSpaceOwner, name);
    notes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  " << name << " backup notes: " << notes << "\n";
    check(error.empty(), name + ": saved: " + error);
    check(fs::exists(pathFromQString(record)), name + ": the record the restore reads stays");
    check(!fs::exists(pathFromUtf8(stick.backups()) / pathFromUtf8(ids.back())), name + ": another goes");
    check(has(notes, "A change you haven't saved yet needs"), name + ": the summary says why it stayed");
    check(editing.session->pendingCount() == 1, name + ": the restore is still staged");
}

// Cut off after the files are deleted, here by a list that cannot be written:
// the staged rating is kept, and the next Free Up Space heals the list.
void freeUpStagedCutOff()
{
    const std::string name = "free-up-staged-cut-off";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan one.mp3"), orphan(stick, "orphan two.mp3")};
    const std::string list = pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root));
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString ratingId = edit->id();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    stick.leave(0);
    // The list is written whole beside itself, then renamed over.
    infrastructure::setDurableStepFailureForTests([&list](const std::string &path, infrastructure::DurableStep) {
        return application::samePath(path, list) || application::samePath(path, list + ".tmp-seabass-write") ? ENOSPC
                                                                                                             : 0;
    });
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    infrastructure::setDurableStepFailureForTests({});
    std::cout << "  " << name << " says: " << error << "\n";
    check(!isThere(files.front()) && !isThere(files.back()), name + ": the files are gone");
    const std::string cutNotes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    check(has(cutNotes, "list of files waiting to be deleted could not be updated"),
          name + ": the summary says the list could not be updated: " + cutNotes);
    std::vector<infrastructure::cleanup::PendingDeletion> left;
    infrastructure::cleanup::PendingDeletionManifest manifest(list, pathToUtf8(stick.root));
    check(manifest.readAll(left) && left.size() == 2, name + ": the list still names them");
    check(stagedIds(editing) == std::set<QString>{ratingId}, name + ": the rating is still staged");

    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), left)),
          name + ": Free Up Space again");
    const std::string again = savePart(editing, FreeUpSpaceOwner, name);
    check(again.empty(), name + ": saved again: " + again);
    left.clear();
    check(manifest.readAll(left) && left.empty(), name + ": the list is whole again");
    check(stagedIds(editing) == std::set<QString>{ratingId}, name + ": the rating is still staged");
    stick.makeRoom();
    const std::string saved = editing.save();
    check(saved.empty() && editing.session->pendingCount() == 0, name + ": the rating saves: " + saved);
}

// The stick pulled with both kinds staged: the notice shows, both are kept
// for it, and Save on quit saves them once it is back.
void freeUpPulledThenSaveAll()
{
    const std::string name = "free-up-pulled";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [name](const QString &) { return EditSessionRegistry::ProbedIdentity{QString::fromStdString("uuid-" + name), true}; });
    {
        Editing editing(stick, name);
        const QString library = QStringLiteral("lib-") + QString::fromStdString(name);
        check(editing.session->stage(rating(stick)), name + ": the rating is staged");
        check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
              name + ": Free Up Space takes ticks beside it");
        editing.registry.onStickRemoved(library, QStringLiteral("FULL"));
        check(editing.registry.stickRemovedSession() == editing.session, name + ": the notice shows");
        check(editing.session->pendingCount() == 2, name + ": both are kept for the stick");
        editing.registry.onStickReturned(library, QStringLiteral("hardware"), pathToQString(stick.root));
        editing.registry.saveAll();
        const std::string error = editing.ended();
        check(error.empty() && editing.session->pendingCount() == 0, name + ": Save on quit saves both: " + error);
        check(!isThere(files.front()), name + ": the file is gone");
        check(stick.contents() != before, name + ": and the rating is on the stick");
    }
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

// To verify (#471): an entry added to the list of files waiting to be deleted
// after the tick does not make Free Up Space's part read the list as changed
// since. Added here by hand, as Delete Tracks' save adds one, not by a staged
// Delete Tracks.
void freeUpAfterListGrew()
{
    const std::string name = "free-up-list-grew";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    const infrastructure::cleanup::PendingDeletion added = orphan(stick, "deleted track.mp3");
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    const QVariantMap summary = editing.session->lastSummary();
    check(error.empty() && !isThere(files.front()), name + ": the ticked file goes: " + error);
    check(summary.value(QStringLiteral("skipped")).toInt() == 0
              && !has(summary.value(QStringLiteral("notes")).toString().toStdString(), "not on this stick's list"),
          name + ": nothing is said to have changed since the tick");
    std::vector<infrastructure::cleanup::PendingDeletion> left;
    check(infrastructure::cleanup::PendingDeletionManifest(
              pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root))
                  .readAll(left)
              && left.size() == 1 && left.front().filePath == added.filePath,
          name + ": the file added since stays listed");
}

// To verify (#471): a backup record removed only halfway, as a pull in the
// middle of Free Up Space leaves one. With its manifest it is listed again,
// and can be removed again; without, it is no record and not listed.
void halfRemovedRecord()
{
    const std::string name = "half-removed-record";
    Stick stick(name);
    withPlaylist(stick);
    withPlaylist(stick);
    const std::vector<application::BackupRecord> records = backup::FilesystemBackupStore(stick.backups()).list();
    check(records.size() >= 2, name + ": two records");
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(pathFromUtf8(records[0].path))) {
        if (entry.path().filename() != ".manifest") {
            fs::remove(entry.path(), ec);
        }
    }
    fs::remove(pathFromUtf8(records[1].path) / ".manifest", ec);
    backup::FilesystemBackupStore store(stick.backups());
    const auto stale = store.staleAutomaticRecords({});
    check(stale.size() == 1 && stale.front().id == records[0].id,
          name + ": the one with its manifest is listed again, the other not");
    check(!store.isRestorable(records[0].id), name + ": and offers nothing to restore");
    Editing editing(stick, name);
    check(editing.session->stage(std::make_unique<PruneStaleBackupsChange>(
              stick.pioneerQ(), std::vector<std::string>{records[0].id}, 0, std::set<std::string>{})),
          name + ": staged");
    const std::string error = editing.save();
    check(error.empty() && !fs::exists(pathFromUtf8(records[0].path)), name + ": removed the second time: " + error);
}

// Free Up Space and the kept analyses a staged change carries (#471): the
// kept originals of a track, keyed by its path, which a staged change takes
// along to the track's new name, back to its old one, or keeps as the
// original before it writes its own. Free Up Space lists them (as kept for a
// track no longer on the stick, or not), and neither its tick nor its save
// may remove them first.
struct KeptOfTrack
{
    fs::path rekordbox, record, engine;
};
KeptOfTrack plantKept(const Stick &stick, const std::string &file)
{
    const std::string root = infrastructure::paths::normalStickRootForCatalogPath(pathToUtf8(stick.pioneer));
    const std::string key = application::normalizedPathKey(application::stickRelativePathOf(file, root));
    const KeptOfTrack kept{pathFromUtf8(keptRekordboxAnalysisFileOf(root, key)),
                           pathFromUtf8(keptRekordboxRecordFileOf(root, key)),
                           pathFromUtf8(keptEngineAnalysisFileOf(root, key))};
    for (const fs::path &one : {kept.rekordbox, kept.record, kept.engine}) {
        check(!one.empty(), "a kept file has a place for " + file);
        fs::create_directories(one.parent_path());
        std::ofstream(one, std::ios::binary) << "kept";
    }
    return kept;
}

// The session says the staged change needs the three; Free Up Space's part,
// with them ticked beside another kept file, leaves them and says why, and
// the staged change stays staged.
void freeUpLeavesKeptOf(const std::string &name, Stick &stick, Editing &editing, const KeptOfTrack &kept,
                        const QString &changeId)
{
    check(stagedNeed(editing, pathToUtf8(kept.rekordbox)), name + ": the staged change needs rekordbox's kept analysis");
    check(stagedNeed(editing, pathToUtf8(kept.record)), name + ": and its record");
    check(stagedNeed(editing, pathToUtf8(kept.engine)), name + ": and the player's kept analysis");
    const fs::path other = kept.rekordbox.parent_path() / "other.tsv.gz";
    std::ofstream(other, std::ios::binary) << "other";
    check(!stagedNeed(editing, pathToUtf8(other)), name + ": and not another track's");
    const auto entry = [](const fs::path &file, const fs::path &record, const char *kind) {
        KeptAnalysisToRemove one;
        one.kind = QString::fromLatin1(kind);
        one.gone = true;  // listed as kept for a track no longer on the stick
        one.info.file = pathToUtf8(file);
        one.info.record = record.empty() ? std::string() : pathToUtf8(record);
        one.info.readable = true;
        one.info.bytes = 4;
        return one;
    };
    check(editing.session->stage(std::make_unique<RemoveKeptAnalysisChange>(
              stick.pioneerQ(), stick.engineQ(),
              std::vector<KeptAnalysisToRemove>{entry(kept.rekordbox, kept.record, "rekordbox"),
                                                entry(kept.engine, {}, "engine"), entry(other, {}, "rekordbox")})),
          name + ": Free Up Space ticks them beside it");
    stick.leave(0);
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    const std::string notes = editing.session->lastSummary().value(QStringLiteral("notes")).toString().toStdString();
    std::cout << "  " << name << " notes: " << notes << "\n";
    check(error.empty(), name + ": saved: " + error);
    check(fs::exists(kept.rekordbox) && fs::exists(kept.record) && fs::exists(kept.engine),
          name + ": the kept analyses the staged change carries stay");
    check(!fs::exists(other), name + ": the other goes");
    check(has(notes, "A change you haven't saved yet needs"), name + ": the summary says why they stayed");
    check(stagedIds(editing) == std::set<QString>{changeId}, name + ": the staged change is still staged");
    stick.makeRoom();
}

// A file found moved, its rows expecting it at "where it was.mp3".
domain::MovedFileFinding movedFinding(const Stick &stick)
{
    domain::MovedFileFinding finding;
    finding.expectedPath = pathToUtf8(stick.root / "Contents" / "where it was.mp3");
    domain::Track row;
    row.filePath = finding.expectedPath;
    finding.rows.push_back(row);
    return finding;
}

// Library Health's relink carries the kept analyses of the old name to the
// new one.
void freeUpSparesRelinkKept()
{
    const std::string name = "free-up-spares-relink-kept";
    Stick stick(name);
    const infrastructure::cleanup::PendingDeletion found = orphan(stick, "moved here.mp3");
    const domain::MovedFileFinding finding = movedFinding(stick);
    const KeptOfTrack kept = plantKept(stick, finding.expectedPath);
    Editing editing(stick, name);
    domain::Track file;
    file.filePath = found.filePath;
    auto relink = std::make_unique<RelinkMovedFileChange>(stick.pioneerQ(), stick.engineQ(), finding, file);
    const QString id = relink->id();
    check(editing.session->stage(std::move(relink)), name + ": the relink is staged");
    check(stagedNeed(editing, found.filePath), name + ": it needs the file found");
    freeUpLeavesKeptOf(name, stick, editing, kept, id);
}

// The relocate as the controller makes it, with the library it repairs.
std::unique_ptr<PendingChange> relocate(const Stick &stick, domain::MovedFileFinding finding, domain::Track file)
{
    return std::make_unique<RelocateMovedFileChange>(std::move(finding), std::move(file), stick.pioneerQ());
}

// Library Health's default repair moves the file back to the name its kept
// analyses are kept under.
void freeUpSparesRelocateKept()
{
    const std::string name = "free-up-spares-relocate-kept";
    Stick stick(name);
    const infrastructure::cleanup::PendingDeletion found = orphan(stick, "moved here.mp3");
    const domain::MovedFileFinding finding = movedFinding(stick);
    const KeptOfTrack kept = plantKept(stick, finding.expectedPath);
    Editing editing(stick, name);
    domain::Track file;
    file.filePath = found.filePath;
    auto repair = relocate(stick, finding, file);
    const QString id = repair->id();
    check(editing.session->stage(std::move(repair)), name + ": the repair is staged");
    freeUpLeavesKeptOf(name, stick, editing, kept, id);
}

// Analyse again and the analysis copies keep the analysis a track has as its
// original only when none is kept yet: removed before they save, theirs would
// be kept as the original. Clean Up's survivor of a group with no catalogued
// copy is a file the list may name.
void freeUpSparesStagedAnalyses()
{
    const std::string name = "free-up-spares-staged-analyses";
    Stick stick(name);
    const std::string root = infrastructure::paths::normalStickRootForCatalogPath(pathToUtf8(stick.pioneer));
    const std::string key = application::normalizedPathKey(application::stickRelativePathOf(stick.file, root));
    const KeptOfTrack kept = plantKept(stick, stick.file);
    Editing editing(stick, name);
    const auto needsOnly = [&](std::unique_ptr<PendingChange> change, const std::string &what,
                               const std::vector<fs::path> &needed) {
        check(editing.session->stage(std::move(change)), name + ": " + what + " is staged");
        for (const fs::path &file : needed) {
            check(stagedNeed(editing, pathToUtf8(file)),
                  name + ": " + what + " needs " + pathToUtf8(file.filename()));
        }
        editing.session->discard();
    };

    auto analysis = std::make_shared<ImportAnalysis>();
    for (int i = 0; i < 16; ++i) {
        analysis->beats.push_back({i * 500.0, i % 4 + 1});
    }
    analysis->bpm = 120.0;
    const std::string stickPath = "/" + pathToGenericUtf8(pathFromUtf8(stick.file).lexically_relative(stick.root));
    needsOnly(std::make_unique<ReanalyseTrackChange>(
                  stick.file, stickPath, pathToQString(stick.root), stick.pioneerQ(), stick.engineQ(),
                  std::vector<ReanalyseTrackChange::AnalysisFileOf>{
                      {QStringLiteral("rekordbox"), "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT"}},
                  analysis, std::string(), QStringLiteral("T"), QStringLiteral("A"), 1),
              "Analyse again", {kept.rekordbox, kept.record, kept.engine});

    application::BeatGridCopyItem item = application::beatGridCopyItemFor(stick.rekordboxTrack, "1", root);
    check(item.ledgerKey == key, name + ": the copy's key is the track's");
    needsOnly(std::make_unique<CopyAnalysisChange>(stick.engineQ(), stick.pioneerQ(), root, item, std::string(),
                                                   application::AnalysisImportOptions{}, std::string(), 1, true),
              "the copy of rekordbox's analysis", {kept.engine});
    needsOnly(std::make_unique<EngineAnalysisChange>(EngineAnalysisChange::Kind::Restore, stick.engineQ(), root, item,
                                                     std::string(), 1, true),
              "the player's analysis", {kept.engine});
    SyncAnalysisChange::Track synced;
    synced.rekordbox = stick.rekordboxTrack;
    needsOnly(std::make_unique<SyncAnalysisChange>(QStringLiteral("sync"), stick.pioneerQ(), stick.engineQ(), root,
                                                   synced, application::AnalysisCopyOptions{}, nullptr, 1, true),
              "the sync's analysis", {kept.engine});
    {
        domain::SyncPlan plan;
        plan.kind = domain::SyncPlan::Kind::AOnly;
        plan.direction = domain::SyncPlan::Direction::ToB;
        plan.match.trackA = stick.rekordboxTrack;
        plan.match.trackB.format = "engine";
        plan.match.trackB.sourceId = "1";
        plan.match.trackB.filePath = stick.file;
        auto sync = std::make_unique<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
        auto rider = std::make_unique<SyncAnalysisChange>(QStringLiteral("sync"), stick.pioneerQ(), stick.engineQ(),
                                                          root, synced, application::AnalysisCopyOptions{}, nullptr, 1,
                                                          true);
        rider->rideIn(sync->id());
        sync->setAnalysisRider(std::move(rider));
        needsOnly(std::move(sync), "Sync Cue Points' row with the analysis", {kept.engine});
    }

    const infrastructure::cleanup::PendingDeletion stray = orphan(stick, "best copy.mp3");
    domain::DuplicateCleanupPlan plan;
    plan.survivor.filePath = stray.filePath;
    plan.survivor.sourceId = "stray";
    needsOnly(std::make_unique<CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), plan, 1),
              "Clean Up's group", {pathFromUtf8(stray.filePath)});
}

// Discard while Free Up Space's part waits for its pulled stick (#229, #471):
// that part (`ownPart`) stops the save, which has written nothing, and is
// discarded; the other page's discards its own part at once, and the save
// carries on with the stick back.
bool discardPart(Editing &editing, const QString &owner)
{
    bool done = false;
    if (!QMetaObject::invokeMethod(editing.session, "discardPart", Q_RETURN_ARG(bool, done), Q_ARG(QString, owner))) {
        editing.session->discardPart(owner);
        return false;
    }
    return done;
}

void freeUpDiscardWhileWaiting(bool ownPart)
{
    const std::string name = ownPart ? "free-up-discard-waiting" : "other-discard-waiting";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [name](const QString &) { return EditSessionRegistry::ProbedIdentity{QString::fromStdString("uuid-" + name), true}; });
    auto &prefetch = application::PrefetchRegistry::instance();
    {
        Editing editing(stick, name);
        auto edit = rating(stick);
        const QString ratingId = edit->id();
        const QString ratingOwner = edit->owner();
        check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
        auto deletes = std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files);
        const QString deletesId = deletes->id();
        check(editing.session->stage(std::move(deletes)), name + ": Free Up Space takes ticks beside it");
        const QString identity = editing.registry.strongStickIdentityAt(pathToQString(stick.root));
        application::CancellationToken readCancel;
        int reader = 0;
        auto ticket = prefetch.begin(pathToUtf8(stick.pioneer), readCancel, &reader, "test", nullptr);
        check(ticket.admitted(), name + ": a background read of the stick");
        const bool started = startPart(editing, FreeUpSpaceOwner);
        check(started && editing.session->writing(), name + ": Free Up Space's part starts");
        // In the stick's write scope before the stick goes: a pull before
        // the save gets there is no pull it hears of.
        const bool waitsForRead = started && tests::waitUntil([&] {
            QCoreApplication::processEvents();
            return editing.session->writeLabel().startsWith(QStringLiteral("Waiting for Seabass to finish reading"));
        }, 10000);
        check(waitsForRead, name + ": it waits for the read: " + editing.session->writeLabel().toStdString());
        prefetch.stickGone(pathToUtf8(stick.root));
        const bool waits = started && tests::waitUntil([&] {
            QCoreApplication::processEvents();
            return editing.session->writeLabel().contains(QStringLiteral("was removed. Nothing was changed"));
        }, 10000);
        check(waits, name + ": the save waits for the stick: " + editing.session->writeLabel().toStdString());
        const bool discarded = discardPart(editing, ownPart ? FreeUpSpaceOwner : ratingOwner);
        check(discarded, name + ": the discard is done, not refused");
        if (!ownPart) {
            check(stagedIds(editing) == std::set<QString>{deletesId}, name + ": the rating is gone at once");
        }
        ticket.release();
        prefetch.stickBack(pathToUtf8(stick.root), identity.toStdString(), true);
        const std::string error = started ? editing.ended() : std::string("(not started)");
        std::cout << "  " << name << " says: " << error << "\n";
        if (ownPart) {
            check(isThere(files.front()), name + ": the stopped save deleted nothing");
            check(stagedIds(editing) == std::set<QString>{ratingId}, name + ": Free Up Space's part is discarded, "
                                                                           "the rating still staged");
            const QVariantMap said = editing.session->lastSummary();
            check(said.value(QStringLiteral("discardedPart")).toBool() && !said.value(QStringLiteral("discarded")).toBool(),
                  name + ": the save's end says a part was discarded, not the changes");
        } else {
            check(error.empty() && !isThere(files.front()), name + ": Free Up Space's part saves: " + error);
            check(editing.session->pendingCount() == 0, name + ": nothing is staged");
        }
        same(before, stick.contents(), name + ": the rating is not written");
        prefetch.forgetOwner(&reader);
        editing.session->discard();
    }
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

// A part named with a background save that does not start, a save writing
// already, is not kept for the next save (#471): that saves everything.
void partNotKeptPastABusySave()
{
    const std::string name = "part-not-kept";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    auto &prefetch = application::PrefetchRegistry::instance();
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString ratingOwner = edit->owner();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    application::CancellationToken readCancel;
    int reader = 0;
    auto ticket = prefetch.begin(pathToUtf8(stick.pioneer), readCancel, &reader, "test", nullptr);
    const bool started = startPart(editing, FreeUpSpaceOwner);
    check(started && editing.session->writing(), name + ": Free Up Space's part is saving");
    check(startPart(editing, ratingOwner, "saveInBackground"), name + ": the other page's Save is pressed meanwhile");
    ticket.release();
    prefetch.forgetOwner(&reader);
    const std::string freed = started ? editing.ended() : std::string("(not started)");
    check(freed.empty() && !isThere(files.front()), name + ": Free Up Space's part saved: " + freed);
    check(editing.session->pendingCount() == 1, name + ": the rating still staged");
    const std::string saved = editing.save();
    check(saved.empty() && editing.session->pendingCount() == 0, name + ": the next save saves it: " + saved);
    check(stick.contents() != before, name + ": the rating is on the stick");
}

// Free Up Space's Save taken by a save held for an import (#471): when the
// import lets it run, it saves Free Up Space's part, not the import's too.
void freeUpPartThroughHeldSave()
{
    const std::string name = "free-up-held-save";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString ratingId = edit->id();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    int handled = 0;
    editing.session->setSaveHandledBy([&handled] { ++handled; });
    const bool started = startPart(editing, FreeUpSpaceOwner);
    check(started && handled == 1 && editing.session->saveOwed(), name + ": the held save takes Free Up Space's Save");
    editing.session->setSaveHandledBy({});
    if (!started) {
        return;
    }
    check(editing.session->owedPart() == FreeUpSpaceOwner, name + ": owed for Free Up Space's part");
    // As the import runs it once its copy is ahead: naming the owed part.
    editing.session->saveInBackground(editing.session->owedPart());
    const std::string error = editing.ended();
    check(error.empty() && !isThere(files.front()), name + ": Free Up Space's part saved: " + error);
    check(stagedIds(editing) == std::set<QString>{ratingId}, name + ": the rating still staged");
    same(before, stick.contents(), name + ": and not written");
}

// Free Up Space's Save is owed while an import copies ahead, and what is
// ticked changes meanwhile (#650): the yes was for what was ticked then, so
// that Save is taken back, without a file going. Another page's Save owed
// with it still runs, for that page's part alone.
void ticksAfterAnOwedSaveTakeItBack()
{
    const std::string name = "free-up-ticked-while-owed";
    Stick stick(name);
    const Orphans one{orphan(stick, "one.mp3")};
    const Orphans both{one.front(), orphan(stick, "two.mp3")};
    Editing editing(stick, name);
    LibraryEditSession *session = editing.session;
    auto edit = rating(stick);
    const QString ratingOwner = edit->owner();
    check(session->stage(std::move(edit)), name + ": the rating is staged");
    check(session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), one)), name + ": one file is ticked");
    QStringList said;
    QObject::connect(session, &LibraryEditSession::owedSaveTakenBack, session, [&said](const QString &text) { said << text; });
    session->setSaveHandledBy([] {});
    check(startPart(editing, FreeUpSpaceOwner) && session->saveOwed(), name + ": its Save is owed");
    check(session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), both)), name + ": another file is ticked");
    check(!session->saveOwed() && session->owedSaveDropped().contains(QStringLiteral("Press Free Up Space again")),
          name + ": the Save is taken back: " + session->owedSaveDropped().toStdString());
    check(said.size() == 1 && said.front().contains(QStringLiteral("nothing was removed")), name + ": and it is said");

    // Asked again, and the other page's Save pressed as well.
    check(startPart(editing, FreeUpSpaceOwner) && startPart(editing, ratingOwner), name + ": both Saves are pressed");
    check(session->saveOwed() && session->owedPart().isEmpty() && said.size() == 1, name + ": owed for everything");
    check(session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), one)), name + ": one is unticked");
    check(session->saveOwed() && session->owedPart() == ratingOwner && said.size() == 2,
          name + ": the other page's Save alone is still owed");
    session->setSaveHandledBy({});
    session->saveInBackground(session->owedPart());
    const std::string error = editing.ended();
    check(error.empty() && isThere(both.front()) && isThere(both.back()), name + ": it saves, and no file goes: " + error);
    check(session->pendingCountOf(FreeUpSpaceOwner) == 1 && session->pendingCount() == 1,
          name + ": Free Up Space's part waits for its own Save");

    // Unticked altogether: taken back, with nothing to say.
    session->setSaveHandledBy([] {});
    check(startPart(editing, FreeUpSpaceOwner) && session->saveOwed(), name + ": owed once more");
    session->unstage(DeletePendingFilesChange::changeId());
    check(!session->saveOwed() && session->owedSaveDropped().isEmpty() && said.size() == 3 && said.back().isEmpty(),
          name + ": with nothing ticked nothing is owed");
    session->setSaveHandledBy({});
}

// A save naming no part while a Save is owed for one (Undo Last Save, Save on
// quit, before the import runs the owed Save) is a save of everything, not
// of the owed part (#471).
void unnamedSaveDuringOwed()
{
    const std::string name = "unnamed-save-owed";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    editing.session->setSaveHandledBy([] {});
    const bool started = startPart(editing, FreeUpSpaceOwner);
    editing.session->setSaveHandledBy({});
    check(started && editing.session->saveOwed() && editing.session->owedPart() == FreeUpSpaceOwner,
          name + ": a Save owed for Free Up Space's part");
    if (!started) {
        return;
    }
    editing.session->save();
    const std::string error = editing.ended();
    check(error.empty() && editing.session->pendingCount() == 0, name + ": both parts saved: " + error);
    check(!isThere(files.front()) && stick.contents() != before, name + ": the file gone, the rating written");
    check(!editing.session->saveOwed(), name + ": nothing owed");
}

// A part discarded is no discard of the other page's changes (#471): the
// pages that keep their own list of what they staged forget it only when
// their own changes went (changesDiscarded), and a page's Discard with
// nothing of its own staged leaves the other page's alone.
void partDiscardTellsItsOwnPage()
{
    const std::string name = "part-discard-signal";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan.mp3")};
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString ratingId = edit->id();
    const QString ratingOwner = edit->owner();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    bool done = discardPart(editing, FreeUpSpaceOwner);
    check(done && stagedIds(editing) == std::set<QString>{ratingId},
          name + ": Free Up Space's Discard with nothing of its own leaves the rating");
    check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
          name + ": Free Up Space takes ticks beside it");
    int whole = 0;
    QObject::connect(editing.session, &LibraryEditSession::changesDiscarded, [&whole] { ++whole; });
    done = discardPart(editing, FreeUpSpaceOwner);
    check(done && stagedIds(editing) == std::set<QString>{ratingId}, name + ": Free Up Space's part goes");
    check(whole == 0, name + ": the rating's page is not told its changes went");
    auto deletes = std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files);
    const QString deletesId = deletes->id();
    check(editing.session->stage(std::move(deletes)), name + ": ticked again");
    done = discardPart(editing, ratingOwner);
    check(done && stagedIds(editing) == std::set<QString>{deletesId},
          name + ": the rating's part goes");
    check(whole == 1, name + ": and its page is told");
    editing.session->discard();
}

// Carry On, answered on Free Up Space's Save after a save that was cut off
// (#471): what that save wrote is put back, then Free Up Space's part saved;
// the other page's changes stay staged for its own Save.
void carryOnSavesThePart()
{
    const std::string name = "carry-on-part";
    Stick stick(name);
    const auto before = stick.contents();
    const Orphans files{orphan(stick, "orphan.mp3")};
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [name](const QString &) { return EditSessionRegistry::ProbedIdentity{QString::fromStdString("uuid-" + name), true}; });
    {
        Editing editing(stick, name);
        auto edit = rating(stick);
        const QString owner = edit->owner();
        check(editing.session->stage(std::make_unique<FillStick>(stick, owner)), name + ": the filling is staged");
        check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
        const std::string cut = editing.save();
        std::cout << "  " << name << " cut off: " << cut << "\n";
        if (cluster > 32 * Kib && stick.contents() == before) {
            check(false, name + ": can't be set up with clusters of " + std::to_string(cluster / Kib) + " KB");
            EditSessionRegistry::setStickIdentityProbeForTesting({});
            return;
        }
        check(editing.session->interruptedSave() && editing.session->pendingCount() == 2,
              name + ": cut off, still staged, and to put back");
        const std::set<QString> others = stagedIds(editing);
        stick.makeRoom();
        check(editing.session->stage(std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files)),
              name + ": Free Up Space takes ticks beside them");
        editing.session->confirmCarryOn();
        const std::string error = savePart(editing, FreeUpSpaceOwner, name);
        const QVariantMap summary = editing.session->lastSummary();
        std::cout << "  " << name << " carried on: " << error << "\n";
        check(error.empty() && !isThere(files.front()), name + ": Free Up Space's part saved: " + error);
        check(summary.value(QStringLiteral("owner")).toString() == FreeUpSpaceOwner,
              name + ": the summary is Free Up Space's");
        check(stagedIds(editing) == others, name + ": the other page's changes still staged");
        check(!editing.session->interruptedSave(), name + ": what the cut-off save wrote is put back");
        same(before, stick.contents(), name + ": the libraries are as before the cut-off save");
        const std::string saved = editing.save();
        check(saved.empty() && editing.session->pendingCount() == 0, name + ": the other page's Save saves them: " + saved);
    }
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

// Free Up Space's part refused (#471): the summary counts and names that part
// alone, so Free Up Space's lists are listed again, and the rating is not
// counted.
void refusedPartSummary()
{
    const std::string name = "refused-part";
    Stick stick(name);
    const Orphans files{orphan(stick, "orphan one.mp3"), orphan(stick, "orphan two.mp3")};
    Editing editing(stick, name);
    check(editing.session->stage(rating(stick)), name + ": the rating is staged");
    const int ratingUnits = editing.session->pendingUnits();
    auto deletes = std::make_unique<DeletePendingFilesChange>(stick.pioneerQ(), files);
    const QString unit = deletes->unit();
    check(editing.session->stage(std::move(deletes)), name + ": Free Up Space takes ticks beside it");
    const int partUnits = editing.session->pendingUnits() - ratingUnits;
    // Back with only its label and size to go by: maybe another stick.
    editing.session->setStickPresent(false, QStringLiteral("hardware"));
    editing.session->setStickPresent(true, QStringLiteral("weak"));
    const std::string error = savePart(editing, FreeUpSpaceOwner, name);
    const QVariantMap summary = editing.session->lastSummary();
    std::cout << "  " << name << " says: " << error << "\n";
    check(!error.empty() && isThere(files.front()), name + ": refused");
    check(summary.value(QStringLiteral("owner")).toString() == FreeUpSpaceOwner, name + ": the summary is Free Up Space's");
    check(summary.value(QStringLiteral("total")).toInt() == partUnits && summary.value(QStringLiteral("unit")).toString() == unit,
          name + ": and counts its part alone: " + std::to_string(summary.value(QStringLiteral("total")).toInt()) + " of "
              + std::to_string(partUnits));
    check(editing.session->pendingCount() == 2, name + ": both still staged");
    editing.session->discard();
}

// With nothing of Free Up Space's staged, its page counts nothing to save
// and its Save saves nothing (#471): not the other page's changes.
void freeUpCountsItsOwn()
{
    const std::string name = "free-up-own-count";
    Stick stick(name);
    const auto before = stick.contents();
    Editing editing(stick, name);
    auto edit = rating(stick);
    const QString owner = edit->owner();
    check(editing.session->stage(std::move(edit)), name + ": the rating is staged");
    check(editing.session->pendingCountOf(FreeUpSpaceOwner) == 0, name + ": Free Up Space counts nothing of its own");
    check(editing.session->pendingCountOf(owner) == 1, name + ": the rating's page counts it");
    check(startPart(editing, FreeUpSpaceOwner), name + ": Free Up Space's Save is pressed");
    check(!editing.session->writing() && editing.finished.isEmpty() && !editing.finished.wait(500),
          name + ": nothing is saved");
    check(editing.session->pendingCount() == 1, name + ": the rating still staged");
    same(before, stick.contents(), name + ": and not written");
}

// A click that saves in two halves, the folders last: with the first on the
// stick, "Nothing was changed" is not so.
void secondHalf()
{
    Stick stick("second-half");
    const auto before = stick.contents();
    Editing editing(stick, "second-half");
    check(editing.session->stage(rating(stick)), "second half: the rating is staged");
    check(editing.session->stage(std::make_unique<CreateFolderChange>(stick.pioneerQ(), stick.engineQ(), "Folder", AllThree)),
          "second half: the folder is staged");
    const auto filled = QObject::connect(editing.session, &LibraryEditSession::changeApplied, editing.session,
                                         [&stick] { stick.leave(ForAJournalOnly); });
    const std::string error = editing.save();
    QObject::disconnect(filled);
    std::cout << "  second-half says: " << error << "\n";
    check(has(error, "Your other edits are saved") && has(error, "Nothing more was changed")
              && !has(error, "Nothing was changed"),
          "second half: says what is on the stick and what is not");
    check(!editing.session->lastSummary().value(QStringLiteral("noRoom")).toBool(),
          "second half: not said as a save that wrote nothing");
    check(editing.session->pendingCount() == 1, "second half: the folder stays staged");
    check(stick.records() > 0, "second half: the first half's backup stays");
    stick.makeRoom();
    const std::string again = editing.save();
    check(again.empty() && editing.session->pendingCount() == 0, "second half: saved once there is room: " + again);
    check(stick.contents() != before, "second half: and on the stick");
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
    section += testing::incompressible(bytes, std::hash<std::string>{}(analysisFile) | 1);
    AnlzFile file = AnlzFile::readRaw(analysisFile);
    file.sections.push_back({0x50575639, section});
    file.writeRaw(analysisFile);
}

// Cues of many tracks, on OneLibrary's own rows. The analysis files they are
// written to hold most of what the save backs up, and are named in no row a
// page has: not counted, the backup filled the stick halfway through.
void manyOneLibraryTracks()
{
    const std::string name = "onelibrary-tracks";
    constexpr std::size_t Tracks = 20;
    constexpr std::uint64_t Room = 8 * Mib;  // for the database, not for the analysis files
    Stick stick(name);
    const std::string pioneer = pathToUtf8(stick.pioneer);
    std::vector<domain::Track> tracks;
    std::set<std::string> files;
    for (const domain::Track &track : infrastructure::onelibrary::OneLibraryReader(pioneer).readAll()) {
        const std::string ext =
            track.analysisFile.empty() ? std::string() : infrastructure::rekordbox::extAnlzPath(pioneer, track.analysisFile);
        if (tracks.size() == Tracks || track.cues.empty() || ext.empty() || !fs::exists(pathFromUtf8(ext))
            || !files.insert(application::normalizedPathKey(ext)).second) {
            continue;
        }
        enlarge(ext, 512 * Kib);
        tracks.push_back(track);
    }
    check(tracks.size() == Tracks, name + ": the fixture has enough tracks with cues in OneLibrary");
    const auto before = stick.contents();
    const int records = stick.records();
    Editing editing(stick, name);
    for (const domain::Track &track : tracks) {
        std::vector<domain::CuePoint> cues = track.cues;
        for (domain::CuePoint &cue : cues) {
            cue.positionMs += 5.0;
            cue.loopEndMs += cue.isLoop ? 5.0 : 0.0;
        }
        check(editing.session->stage(std::make_unique<AlignCuesChange>(stick.pioneerQ(), track, cues, 0.0,
                                                                       static_cast<int>(cues.size()))),
              name + ": staged");
    }
    const int staged = editing.session->pendingCount();
    stick.leave(Room);
    const std::string error = editing.save();
    std::cout << "  " << name << " says: " << error << "\n";
    // By the backup, which holds the analysis files now and fills the stick by
    // itself, before anything is written.
    check(has(error, "Not saved: the stick is full") && has(error, "Nothing was changed"), name + ": refused before it writes");
    same(before, stick.contents(), name + ": refused");
    check(stick.records() == records, name + ": no backup of it is left");
    check(editing.session->pendingCount() == staged && !editing.session->interruptedSave(), name + ": all still staged");
    if (editing.session->interruptedSave()) {
        return;
    }
    stick.makeRoom();
    const std::string again = editing.save();
    check(again.empty() && editing.session->pendingCount() == 0, name + ": saved once there is room: " + again);
    // In the save's own record, whole before the first write: not in a second
    // one made track by track.
    std::error_code ec;
    for (fs::directory_iterator it(pathFromUtf8(stick.backups()), ec), end; !ec && it != end; it.increment(ec)) {
        check(!has(pathToUtf8(it->path().filename()), "onelibrary-cues"), name + ": one record holds them all");
    }
    std::size_t changed = 0;
    const auto after = stick.contents();
    for (const auto &[file, bytes] : before) {
        changed += file.ends_with(".EXT") && after.count(file) && after.at(file) != bytes ? 1 : 0;
    }
    check(changed == Tracks, name + ": and every track's analysis file is written");
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": Undo ends well: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// An undo asks for its own room, which is less than a save has to have: one
// that fits is not held to a save's.
void undoFits()
{
    Stick stick("undo-fits");
    const auto before = stick.contents();
    Editing editing(stick, "undo-fits");
    check(editing.session->stage(rating(stick)), "undo fits: staged");
    const std::string saved = editing.save();
    check(saved.empty(), "undo fits: saved: " + saved);
    const std::uint64_t Room = beside(1900 * Kib, 16);
    const fs::path rekordbox = stick.pioneer / "rekordbox";
    check(SaveContext::roomToPutBack({{pathToUtf8(rekordbox / "export.pdb"), {}},
                                      {pathToUtf8(rekordbox / "exportLibrary.db"), {}},
                                      {pathToUtf8(stick.engine / "Database2" / "m.db"), {}}})
              > Room,
          "undo fits: a save would need more room than this, or the case shows nothing");
    stick.leave(Room);
    const std::string undone = editing.undo();
    check(undone.empty(), "undo fits: undone: " + undone);
    same(before, stick.contents(), "undo fits: undone");
}

// A -wal another program left beside a database goes back whole too.
void leftoverWal()
{
    Stick stick("leftover-wal");
    const std::string database = pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db");
    const std::uint64_t size = fs::file_size(pathFromUtf8(database));
    const std::uint64_t without = SaveContext::roomToPutBack({{database, {}}});
    std::ofstream(pathFromUtf8(database + "-wal"), std::ios::binary) << std::string(3 * Mib, 'w');
    const std::uint64_t with = SaveContext::roomToPutBack({{database, {}}});
    // Its place, and its copy while it goes back, larger than the database's.
    check(with == without + 3 * Mib + (3 * Mib - size),
          "leftover -wal: counted: " + std::to_string(without) + " and " + std::to_string(with));
}

// An import copies its audio first and is held to the room after that: it has
// to have counted the same.
void askedAhead()
{
    Stick stick("asked-ahead");
    std::ofstream(stick.engine / "Database2" / "m.db-wal", std::ios::binary) << std::string(Mib, 'w');
    std::vector<BackupTarget> libraries{{pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"), {}},
                                        {pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db"), {}},
                                        {pathToUtf8(stick.engine / "Database2" / "m.db"), {}}};
    const std::uint64_t ahead = SaveContext::roomToSave(libraries);
    // The files it brings are its own to count.
    BackupTarget song{pathToUtf8(stick.root / "Contents" / "New" / "song.MP3"), {}};
    song.removeOnRestoreIfAbsent = true;
    libraries.push_back(song);
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
    backup::spaceMeterForTesting() = [](const fs::path &, std::error_code &) {
        backup::SpaceFigures figures;
        figures.filesystemBytes = 0;
        return std::optional<backup::SpaceFigures>(figures);
    };
    const auto asked = ctx.shortOfRoomToPutBack(libraries, true);
    check(asked && asked->needed == ahead, "asked ahead: an import counts what its save asks");
}

// The import record not level when a save of cues alone starts: Engine's
// database is written by it all the same, and is counted then.
void notLevel()
{
    Stick stick("not-level");
    const std::string pioneer = pathToUtf8(stick.pioneer);
    const std::string engine = pathToUtf8(stick.engine);
    const std::string database = pathToUtf8(stick.engine / "Database2" / "m.db");
    const auto level = [&] {
        const auto state = infrastructure::engine::readRekordboxImportState(engine, pioneer);
        return state.error.empty() && state.engineCounter == state.librarySequence;
    };
    const auto says = [](std::uint64_t bytes) {
        backup::spaceMeterForTesting() = [bytes](const fs::path &, std::error_code &) {
            backup::SpaceFigures figures;
            figures.filesystemBytes = bytes;
            return std::optional<backup::SpaceFigures>(figures);
        };
    };
    std::uint64_t needed = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        std::vector<BackupTarget> targets = align(stick)->filesToBackup(ctx);
        const std::uint64_t cuesAlone = SaveContext::roomToPutBack(targets);
        targets.push_back({database, {}});
        // Its backup is made after the changes, so that is still to come.
        needed = SaveContext::roomToPutBack(targets) + fs::file_size(pathFromUtf8(database));
        check(cuesAlone < needed, "not level: Engine's database makes the difference");
    }
    Editing editing(stick, "not-level");
    // Level, less is enough.
    check(editing.session->stage(align(stick)), "not level: staged, level");
    says(needed - 1);
    std::string error = editing.save();
    check(error.empty(), "not level: a record that is level asks for nothing: " + error);
    says(std::uint64_t{1} << 40);
    error = editing.undo();
    check(error.empty(), "not level: undone: " + error);

    const auto apart = [&] {
        std::string failed;
        const auto state = infrastructure::engine::readRekordboxImportState(engine, pioneer);
        check(infrastructure::engine::markRekordboxLibraryImported(engine, state.librarySequence + 7, &failed),
              "not level: the record is put apart: " + failed);
    };
    apart();
    const auto before = stick.contents();
    check(editing.session->stage(align(stick)), "not level: staged");
    says(needed - 1);
    error = editing.save();
    check(has(error, "not enough room on the stick") && editing.session->pendingCount() == 1, "not level: refused: " + error);
    same(before, stick.contents(), "not level: refused");
    says(needed);
    error = editing.save();
    check(error.empty() && level(), "not level: saved with one byte more, and level: " + error);

    // A save that writes no library is not refused for it, and leaves the
    // record alone where Engine's database could not be put back.
    says(std::uint64_t{1} << 40);
    apart();
    const std::string was = testing::fileBytes(pathFromUtf8(database));
    const std::string file = pathToUtf8(stick.pioneer / "MYSETTING.DAT");
    check(editing.session->stage(std::make_unique<WriteSettings>(file)), "not level: a setting is staged");
    says(ForAJournalOnly);
    error = editing.save();
    check(error.empty() && testing::fileBytes(pathFromUtf8(file)) == "changed\n", "not level: the setting is saved: " + error);
    check(testing::fileBytes(pathFromUtf8(database)) == was, "not level: Engine's database is not written without room");
}

// Writes the Engine database it declares, and then a file it does not.
class LateFile : public PendingChange
{
public:
    LateFile(std::string database, std::string late, std::vector<std::string> &seen)
        : m_database(std::move(database)), m_late(std::move(late)), m_seen(seen)
    {
    }
    QString id() const override { return QStringLiteral("test:late"); }
    QString description() const override { return QStringLiteral("write a file not declared"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_database, "full-stick-late"}}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const auto write = [&](const std::string &file) {
            const auto told = [&] { m_seen = ctx.undeclaredFiles(); };
            try {
                ctx.backupOnce(file, "full-stick-late");
            } catch (...) {
                told();
                throw;
            }
            told();
            return infrastructure::writeFileDurablyAtomic(file, testing::fileBytes(pathFromUtf8(file)) + "changed");
        };
        return write(m_database) && write(m_late) ? ChangeOutcome::success()
                                                  : ChangeOutcome::failure(QStringLiteral("not written"));
    }

private:
    std::string m_database, m_late;
    std::vector<std::string> &m_seen;
};

// Makes new files, which it could not name before, until it is stopped.
class NewFiles : public PendingChange
{
public:
    NewFiles(const Stick &stick, std::uint64_t &left) : NewFiles(stick, left, pathToUtf8(stick.engine / "Database2" / "m.db"), {}) {}
    // Over a database of its own, and with a file it backs up late.
    NewFiles(const Stick &stick, std::uint64_t &left, std::string database, std::string late)
        : m_stick(stick), m_left(left), m_database(std::move(database)), m_late(std::move(late))
    {
    }
    QString id() const override { return QStringLiteral("test:new"); }
    QString description() const override { return QStringLiteral("make new files"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_database, "full-stick-new"}}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        bool written = true;
        for (const std::string &file : {m_database, m_late}) {
            if (written && !file.empty()) {
                ctx.backupOnce(file, "full-stick-new");
                written = infrastructure::writeFileDurablyAtomic(file, testing::fileBytes(pathFromUtf8(file)) + "changed");
            }
        }
        for (int i = 0; written && i < 100; ++i) {
            m_left = m_stick.freeBytes();
            const std::string file = pathToUtf8(m_stick.pioneer / ("NEW" + std::to_string(i) + ".DAT"));
            ctx.backupAllNow({{file, "full-stick-new", true}});
            ctx.protectForThisChange(file);
            written = infrastructure::writeFileDurablyAtomic(file, testing::incompressible(64 * Kib));
        }
        return written ? ChangeOutcome::success() : ChangeOutcome::failure(QStringLiteral("not written"));
    }

private:
    const Stick &m_stick;
    std::uint64_t &m_left;
    std::string m_database, m_late;
};

// Files made on the way do not take the room to put the save back either.
void newFiles()
{
    Stick stick("new-files");
    const auto before = stick.contents();
    const std::uint64_t database = fs::file_size(stick.engine / "Database2" / "m.db");
    std::uint64_t left = 0;
    Editing editing(stick, "new-files");
    check(editing.session->stage(std::make_unique<NewFiles>(stick, left)), "new files: staged");
    stick.leave(2 * database + 2 * Mib + 4 * cluster);
    const std::string error = editing.save();
    std::cout << "  new-files says: " << error << "\n";
    check(!error.empty() && left > database, "new files: stopped with room left for the database: " + std::to_string(left));
    check(!editing.session->interruptedSave(), "new files: not left half done");
    same(before, stick.contents(), "new files: put back");
}

// The largest file to put back is not always one the change named: a -wal
// larger than its database, and a file backed up on the way.
void roomForTheLargest()
{
    constexpr std::uint64_t Large = 2 * Mib;
    for (const bool lateOne : {false, true}) {
        const std::string name = lateOne ? "a large late file" : "a large -wal";
        Stick stick("room-for-the-largest");
        const std::string database = pathToUtf8(stick.pioneer / "OWN.db");
        const std::string large = lateOne ? pathToUtf8(stick.pioneer / "LATE.DAT") : database + "-wal";
        check(infrastructure::writeFileDurablyAtomic(database, testing::incompressible(64 * Kib))
                  && infrastructure::writeFileDurablyAtomic(large, testing::incompressible(Large)),
              name + ": made");
        const auto before = stick.contents();
        std::uint64_t left = 0;
        Editing editing(stick, "room-for-the-largest");
        check(editing.session->stage(std::make_unique<NewFiles>(stick, left, database, lateOne ? large : std::string())),
              name + ": staged");
        stick.leave(4 * Large);
        const std::string error = editing.save();
        std::cout << "  " << name << " says: " << error << "\n";
        check(!error.empty() && left >= Large, name + ": stopped with room left to put it back: " + std::to_string(left));
        check(!editing.session->interruptedSave(), name + ": not left half done");
        same(before, stick.contents(), name + ": put back");
    }
}

// Engine's cues onto the rekordbox track, as Sync Cue Points stages it: the
// save writes no row of export.pdb, but backs it up (FormatWriteSession).
std::unique_ptr<PendingChange> syncOntoRekordbox(const Stick &stick)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::BOnly;
    plan.direction = domain::SyncPlan::Direction::ToA;
    plan.match.trackA = stick.rekordboxTrack;
    plan.match.trackB.format = "engine";
    plan.match.trackB.sourceId = "1";
    plan.match.trackB.title = "On Engine";
    plan.cuesToApply = {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "", "synced"}};
    return std::make_unique<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
}

// Refused before the first write, not at the backup of export.pdb.
void syncCountsExportPdb()
{
    const std::string name = "sync-export-pdb";
    Stick stick(name);
    const std::string database = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");
    std::uint64_t needed = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        std::vector<BackupTarget> targets = syncOntoRekordbox(stick)->filesToBackup(ctx);
        targets.push_back({database, {}});
        // Its backup is made on the way, so that is still to come.
        needed = SaveContext::roomToPutBack(targets) + fs::file_size(pathFromUtf8(database));
    }
    const auto says = [](std::uint64_t bytes) {
        backup::spaceMeterForTesting() = [bytes](const fs::path &, std::error_code &) {
            backup::SpaceFigures figures;
            figures.filesystemBytes = bytes;
            return std::optional<backup::SpaceFigures>(figures);
        };
    };
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stage(syncOntoRekordbox(stick)), name + ": staged");
    says(needed - 1);
    std::string error = editing.save();
    check(has(error, "not enough room on the stick") && has(error, "Nothing was changed") && editing.session->pendingCount() == 1,
          name + ": refused before it writes: " + error);
    same(before, stick.contents(), name + ": refused");
    if (error.empty()) {
        backup::spaceMeterForTesting() = {};
        return;
    }
    says(needed);
    error = editing.save();
    check(error.empty() && editing.session->pendingCount() == 0, name + ": saved with one byte more: " + error);
    backup::spaceMeterForTesting() = {};
}

// A change that forgot to say what it writes: found and told, and stopped
// where its backup would take the room to put the save back.
void lateFile()
{
    Stick stick("late-file");
    const std::string database = pathToUtf8(stick.engine / "Database2" / "m.db");
    const std::string late = pathToUtf8(stick.pioneer / "LATE.DAT");
    std::ofstream(pathFromUtf8(late), std::ios::binary) << testing::incompressible(1536 * Kib);
    const auto before = stick.contents();
    std::vector<std::string> seen;
    Editing editing(stick, "late-file");
    const std::uint64_t backups = stick.backupBytes();
    check(editing.session->stage(std::make_unique<LateFile>(database, late, seen)), "late file: staged");
    std::string error = editing.save();
    check(error.empty() && seen == std::vector<std::string>{late}, "late file: saved with room, and told: " + error);
    const std::uint64_t record = stick.backupBytes() - backups - 1536 * Kib;  // without the late file
    error = editing.undo();
    check(error.empty(), "late file: undone: " + error);

    seen.clear();
    check(editing.session->stage(std::make_unique<LateFile>(database, late, seen)), "late file: staged again");
    stick.leave(SaveContext::roomToPutBack({{database, {}}}) + record + beside(64 * Kib));
    error = editing.save();
    std::cout << "  late-file says: " << error << "\n";
    check(!error.empty() && seen == std::vector<std::string>{late}, "late file: stopped, and told: " + error);
    check(!editing.session->interruptedSave(), "late file: not left half done");
    same(before, stick.contents(), "late file: put back");
}

// Writes many analysis files and one database, each as much larger as the look
// at the room counts on, with `leaves` free before the first of them, and then
// fails when told to.
class GrowMany : public PendingChange
{
public:
    GrowMany(Stick &stick, std::vector<std::string> files, std::string database, std::uint64_t leaves, bool fails)
        : m_stick(stick), m_files(std::move(files)), m_database(std::move(database)), m_leaves(leaves), m_fails(fails)
    {
    }
    QString id() const override { return QStringLiteral("test:many"); }
    QString description() const override { return QStringLiteral("write many files"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets{{m_database, "full-stick-many"}};
        for (const std::string &file : m_files) {
            targets.push_back({file, "full-stick-many"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        // The backup is made: what is free now is all there is for the rest.
        m_stick.leave(m_leaves);
        // The database first, by what a save may add to it before the rest.
        bool written = grow(ctx, m_database, fs::file_size(pathFromUtf8(m_database)) + 60 * Kib);
        for (const std::string &file : m_files) {
            written = written && grow(ctx, file, 8 * Kib);
        }
        return written && !m_fails ? ChangeOutcome::success()
                                   : ChangeOutcome::failure(written ? QStringLiteral("failed at the end") : QStringLiteral("no room"));
    }

private:
    static bool grow(SaveContext &ctx, const std::string &file, std::uint64_t by)
    {
        ctx.backupOnce(file, "full-stick-many");
        return infrastructure::writeFileDurablyAtomic(file, testing::fileBytes(pathFromUtf8(file)) + std::string(by, 'g'));
    }
    Stick &m_stick;
    std::vector<std::string> m_files;
    std::string m_database;
    std::uint64_t m_leaves;
    bool m_fails;
};

// Many files on a stick with clusters of `size`, or those it has: what is
// asked is far from 64 KB for each, and still enough, to the cluster, when
// every one of them grows and then all go back. The same for its undo.
void manyFiles(const std::string &name, std::uint64_t size)
{
    constexpr std::size_t Files = 400;
    const struct Cluster
    {
        explicit Cluster(std::uint64_t bytes) { cluster = realFileSystem ? cluster : bytes; }
        ~Cluster() { cluster = was; }
        const std::uint64_t was = cluster;
    } clusters(size);
    Stick stick(name);
    const fs::path folder = stick.pioneer / "USBANLZ" / "MANY";
    fs::create_directories(folder);
    std::vector<std::string> files;
    for (std::size_t i = 0; i < Files; ++i) {
        const fs::path file = folder / ("A" + std::to_string(i) + ".EXT");
        std::ofstream(file, std::ios::binary) << std::string(Kib + i * 7919 % (130 * Kib), static_cast<char>('a' + i % 26));
        files.push_back(pathToUtf8(file));
    }
    // Not OneLibrary's: the room for its log would hide growth not counted.
    const std::string database = pathToUtf8(stick.engine / "Database2" / "m.db");
    const auto before = stick.contents();
    std::uint64_t asked = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        asked = SaveContext::roomToPutBack(GrowMany(stick, files, database, 0, false).filesToBackup(ctx));
    }
    std::cout << "  " << name << ": asks " << asked / Kib << " KB for " << Files << " files, in clusters of " << cluster / Kib
              << " KB\n";
    check(asked < 8 * Mib, name + ": not 64 KB for each file");

    Editing editing(stick, name);
    check(editing.session->stage(std::make_unique<GrowMany>(stick, files, database, asked, false)), name + ": staged");
    const std::string saved = editing.save();
    check(saved.empty() && stick.contents() != before, name + ": saved with the room it asks for: " + saved);

    std::optional<std::uint64_t> undoAsks;
    std::error_code ec;
    for (fs::directory_iterator it(pathFromUtf8(stick.backups()), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string id = pathToUtf8(it->path().filename());
        if (has(id, "full-stick-many")) {
            undoAsks = backup::FilesystemBackupStore(stick.backups(), pathToUtf8(stick.root)).restoreSpaceNeeded(id);
        }
    }
    check(undoAsks.has_value(), name + ": the record says what its undo needs");
    stick.leave(undoAsks.value_or(0));
    // As it was asked: its lock and its log are in the figure.
    backup::FilesystemBackupStore::setRoomForTesting(stick.freeBytes());
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone with the room it asks for: " + undone);
    same(before, stick.contents(), name + ": undone");

    stick.makeRoom();
    check(editing.session->stage(std::make_unique<GrowMany>(stick, files, database, asked, true)), name + ": staged again");
    const std::string failed = editing.save();
    std::cout << "  " << name << " says: " << failed << "\n";
    check(has(failed, "failed at the end"), name + ": there is room to write them all: " + failed);
    check(!editing.session->interruptedSave(), name + ": and to put them all back");
    same(before, stick.contents(), name + ": put back");
}

// Thirty edits of one track in OneLibrary, each a transaction of its own in
// the stick's own database: its cues, then ratings.
class EditOneLibrary : public PendingChange
{
public:
    static constexpr int Edits = 30;

    // `leaves`: with exactly that free from here on. `fails`: once it is done.
    EditOneLibrary(Stick &stick, domain::Track track, int number, std::optional<std::uint64_t> leaves, bool fails)
        : m_stick(stick), m_track(std::move(track)), m_number(number), m_leaves(leaves), m_fails(fails)
    {
    }
    QString id() const override { return QStringLiteral("test:onelibrary%1").arg(m_number); }
    QString owner() const override { return QStringLiteral("test"); }
    QString description() const override { return QStringLiteral("edit a track in OneLibrary"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {QStringLiteral("onelibrary")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string pioneer = pathToUtf8(m_stick.pioneer);
        std::vector<BackupTarget> targets{{pathToUtf8(m_stick.pioneer / "rekordbox" / "exportLibrary.db"), "full-stick-edits"}};
        for (const std::string &file : infrastructure::rekordbox::rekordboxCueFilesFor(pioneer, m_track.analysisFile)) {
            targets.push_back({file, "full-stick-edits"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        if (m_leaves) {
            m_stick.leave(*m_leaves);
        }
        auto &writer = sharedOneLibraryWriter(ctx, pathToUtf8(m_stick.pioneer));
        std::vector<domain::CuePoint> cues = m_track.cues;
        for (domain::CuePoint &cue : cues) {
            cue.positionMs += 5.0 + m_number;
            cue.loopEndMs += cue.isLoop ? 5.0 + m_number : 0.0;
        }
        writer.writeCuesForPath(m_track.filePath, cues);
        for (int i = 1; i < Edits; ++i) {
            writer.writeAnnotationForPath(m_track.filePath, 1 + (m_number + i) % 5, std::nullopt);
        }
        return m_fails ? ChangeOutcome::failure(QStringLiteral("failed at the end")) : ChangeOutcome::success();
    }

private:
    Stick &m_stick;
    domain::Track m_track;
    int m_number;
    std::optional<std::uint64_t> m_leaves;
    bool m_fails;
};

// Hundreds of edits of a small OneLibrary alone. SQLite keeps their pages in
// its write-ahead log, which grows to many times the database: with exactly
// the room asked for free they all fit, and go back when the last one fails.
void smallOneLibrary()
{
    const std::string name = "small-onelibrary";
    constexpr std::size_t Tracks = 4;
    constexpr int Changes = 30;
    Stick stick(name);
    const std::string pioneer = pathToUtf8(stick.pioneer);
    std::vector<domain::Track> tracks;
    std::set<std::string> files;
    for (const domain::Track &track : infrastructure::onelibrary::OneLibraryReader(pioneer).readAll()) {
        const std::string ext =
            track.analysisFile.empty() ? std::string() : infrastructure::rekordbox::extAnlzPath(pioneer, track.analysisFile);
        if (tracks.size() < Tracks && !track.cues.empty() && !ext.empty() && fs::exists(pathFromUtf8(ext))
            && files.insert(application::normalizedPathKey(ext)).second) {
            tracks.push_back(track);
        }
    }
    check(tracks.size() == Tracks, name + ": the fixture has enough tracks with cues in OneLibrary");
    if (tracks.size() != Tracks) {
        return;
    }
    check(fs::file_size(stick.pioneer / "rekordbox" / "exportLibrary.db") < 512 * Kib, name + ": the database is small");
    const auto before = stick.contents();
    const auto edits = [&](std::optional<std::uint64_t> leaves, bool fails) {
        std::vector<std::unique_ptr<PendingChange>> changes;
        for (int i = 0; i < Changes; ++i) {
            changes.push_back(std::make_unique<EditOneLibrary>(stick, tracks[static_cast<std::size_t>(i) % Tracks], i,
                                                               i == 0 ? leaves : std::nullopt, fails && i + 1 == Changes));
        }
        return changes;
    };
    std::uint64_t asked = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        std::vector<BackupTarget> targets;
        for (const auto &change : edits(std::nullopt, false)) {
            const auto declared = change->filesToBackup(ctx);
            targets.insert(targets.end(), declared.begin(), declared.end());
        }
        asked = SaveContext::roomToPutBack(targets);
    }
    std::cout << "  " << name << ": asks " << asked / Kib << " KB for " << Changes * EditOneLibrary::Edits << " edits\n";

    Editing editing(stick, name);
    check(editing.session->stageAll(edits(asked, false)), name + ": staged");
    const std::string saved = editing.save();
    check(saved.empty() && stick.contents() != before, name + ": there is room to write them all: " + saved);
    check(!editing.session->interruptedSave(), name + ": not left half done");
    stick.makeRoom();
    if (saved.empty()) {
        const std::string undone = editing.undo();
        check(undone.empty(), name + ": undone: " + undone);
    }
    same(before, stick.contents(), name + ": as it was");

    check(editing.session->stageAll(edits(asked, true)), name + ": staged again");
    const std::string failed = editing.save();
    std::cout << "  " << name << " says: " << failed << "\n";
    check(has(failed, "failed at the end"), name + ": there is room up to the last one: " + failed);
    check(!editing.session->interruptedSave(), name + ": and to put them all back");
    same(before, stick.contents(), name + ": put back");
}

// Covers go into Engine's database itself in a library that keeps them there,
// where a few make it many times as large: counted before the first is written.
void coversInDatabase()
{
    const std::string name = "covers-in-database";
    constexpr int Covers = 12;
    Stick stick(name);
    const std::string database = pathToUtf8(stick.engine / "Database2" / "m.db");
    const std::string jpeg("\xFF\xD8\xFF", 3);
    fs::create_directories(stick.pioneer / "Artwork");
    std::vector<infrastructure::engine::ArtworkEntry> entries;
    for (int i = 0; i < Covers; ++i) {
        infrastructure::engine::ArtworkEntry entry;
        // One without art yet: a track with an art row of the other kind gets
        // its image as a file.
        entry.trackId = testing::sqlScalar(database, "SELECT t.id FROM Track t LEFT JOIN AlbumArt a ON a.id = t.albumArtId "
                                                     "WHERE coalesce(length(a.hash), 0) = 0 ORDER BY t.id LIMIT 1 OFFSET "
                                                         + std::to_string(i) + ";");
        entry.title = "T" + std::to_string(i);
        entry.storage = infrastructure::engine::ArtworkStorage::ImportedPath;
        const fs::path image = stick.pioneer / "Artwork" / ("cover" + std::to_string(i) + ".jpg");
        std::ofstream(image, std::ios::binary)
            << jpeg << testing::incompressible(256 * Kib - jpeg.size(), static_cast<std::uint64_t>(i) + 1);
        entry.imageOnStick = pathToUtf8(image);
        entry.libraryCoversInDatabase = true;
        entries.push_back(entry);
    }
    const auto repairs = [&] {
        std::vector<std::unique_ptr<PendingChange>> changes;
        for (const auto &entry : entries) {
            changes.push_back(std::make_unique<RepairArtworkChange>(stick.engineQ(), entry, Covers, changes.empty()));
        }
        return changes;
    };
    const auto before = stick.contents();
    Editing editing(stick, name);
    check(editing.session->stageAll(repairs()), name + ": staged");
    // The same answer all through the save, so what the backup takes is no
    // part of it.
    const std::uint64_t enough = SaveContext::roomToPutBack({{database, {}}}) + Covers * 256 * Kib;
    check(enough >= 2 * fs::file_size(pathFromUtf8(database)) + Covers * 256 * Kib + Mib, name + ": the database counts twice");
    backup::spaceMeterForTesting() = [enough](const fs::path &, std::error_code &) {
        backup::SpaceFigures figures;
        figures.filesystemBytes = enough - 64 * Kib;
        return std::optional<backup::SpaceFigures>(figures);
    };
    std::string error = editing.save();
    backup::spaceMeterForTesting() = {};
    std::cout << "  " << name << " says: " << error << "\n";
    check(has(error, "not enough room on the stick") && has(error, "Nothing was changed"), name + ": refused before it writes: " + error);
    same(before, stick.contents(), name + ": refused");
    if (error.empty()) {
        return;
    }
    stick.leave(SaveContext::roomToSave({{database, {}}}) + Covers * 256 * Kib + 384 * Kib);
    error = editing.save();
    check(error.empty() && editing.session->pendingCount() == 0, name + ": saved with room for them: " + error);
    check(fs::file_size(pathFromUtf8(database)) > Covers * 256 * Kib, name + ": the covers are in the database");
    stick.makeRoom();
    const std::string undone = editing.undo();
    check(undone.empty(), name + ": undone: " + undone);
    same(before, stick.contents(), name + ": undone");
}

// The rig's save (tst_LiveFullStick.qml): one memory cue on a rekordbox track.
std::unique_ptr<PendingChange> memoryCue(const Stick &stick)
{
    infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick.pioneer));
    for (const auto &track : application::ScanLibrary(rekordbox).execute()) {
        if (!track.filePath.empty()) {
            return std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                  QString::fromStdString(track.sourceId), 30000.0, QStringLiteral("memory"), 0,
                                                  QString(), QStringLiteral("rig F4"), false, 0.0, QStringLiteral("T"));
        }
    }
    check(false, "the rig's libraries have a track");
    return nullptr;
}

// The smallest free room that save goes through with, tried out, to within
// one cluster of the rig's sticks. For fill_and_run in tools/rig-shakedown.sh.
void smallestRoom(const std::string &name, const Make &make, bool rigs)
{
    constexpr std::uint64_t Step = 32 * Kib;
    Stick stick(name, rigs);
    const auto before = stick.contents();
    std::uint64_t asked = 0;
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerQ(), stick.engineQ());
        asked = SaveContext::roomToPutBack(make(stick)->filesToBackup(ctx));
    }
    Editing editing(stick, name);
    std::uint64_t record = 0;
    // Tries it with that room, and leaves the stick as it was.
    const auto goesThrough = [&](std::uint64_t room) {
        check(editing.session->stage(make(stick)), name + ": staged");
        const std::uint64_t backups = stick.backupBytes();
        stick.leave(room);
        const std::string error = editing.save();
        if (error.empty() && record == 0) {
            // The first only: a later one lets the backups before it go.
            record = stick.backupBytes() - backups;
        }
        stick.makeRoom();
        if (error.empty()) {
            const std::string undone = editing.undo();
            check(undone.empty(), name + ": undone: " + undone);
        } else {
            check(has(error, "Not saved"), name + ": refused, not failed half way: " + error);
            editing.session->discard();
        }
        same(before, stick.contents(), name + ": as it was after " + std::to_string(room / Kib) + " KB");
        return error.empty();
    };
    std::uint64_t refusedAt = 0;
    std::uint64_t fitsAt = 8 * Mib;
    if (!goesThrough(fitsAt)) {
        check(false, name + ": 8 MB is enough");
        return;
    }
    while (fitsAt - refusedAt > Step) {
        const std::uint64_t middle = (refusedAt + (fitsAt - refusedAt) / 2) / Block * Block;
        (goesThrough(middle) ? fitsAt : refusedAt) = middle;
    }
    std::cout << "  " << name << ": SMALLEST ROOM " << fitsAt / Kib << " KB (its backup takes " << record / Kib
              << " KB, to put it back it has to have " << asked / Kib << " KB)\n";
    // Some room for the log, the lock, and a file the edit does not declare.
    check(fitsAt >= asked && fitsAt <= asked + record + beside(256 * Kib),
          name + ": what it takes is the backup and what putting it back could need");
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: full_stick_save_test <tests/fixtures/one_stick_two_catalogs> [<tests/fixtures/anonymized_library>]\n";
        return 2;
    }
    fixture = pathFromUtf8(argv[1]);
    if (argc > 2) {
        rigFixture = pathFromUtf8(argv[2]);
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const char *own = std::getenv("FULL_STICK_ROOT");
    realFileSystem = own != nullptr;
    const fs::path scratch = testing::scratchRoot() / "full_stick_save_test";
    sticks = own ? pathFromUtf8(own) : scratch / "sticks";
    if (realFileSystem) {
        // Filled to the last byte: never a disk anything else uses.
        std::error_code ec;
        const fs::space_info space = storageprobe::diskSpace(sticks, ec);
        if (ec || space.capacity > 256 * Mib) {
            std::cerr << "FULL_STICK_ROOT is not a small file system of its own\n";
            return 2;
        }
#if defined(__unix__) || defined(__APPLE__)
        struct statvfs info = {};
        if (::statvfs(sticks.c_str(), &info) != 0) {
            std::cerr << "the clusters of FULL_STICK_ROOT cannot be told\n";
            return 2;
        }
        cluster = info.f_frsize != 0 ? info.f_frsize : info.f_bsize;
#endif
    }
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    fs::create_directories(sticks);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    infrastructure::paths::setStickRootRuleForTesting([](const fs::path &root) { return isUnder(root, sticks); });
    QCoreApplication app(argc, argv);

    // With the room it needs and the room there is (#471).
    const std::vector<const char *> full{"Not saved", "the stick is full", "Nothing was changed", "MB free", "MB is free"};
    const std::vector<const char *> shortOfRoom{"Not saved", "not enough room on the stick", "MB free", "MB is free",
                                                "Nothing was changed"};
    const auto tight = [&](const std::string &name, const Make &make, bool playlist) {
        refused(name, make, playlist, backupBytesOf(make, playlist) + beside(ForAJournalOnly), shortOfRoom);
    };
    const char *only = std::getenv("FULL_STICK_CASE");
    int ran = 0;
    std::vector<std::pair<std::string, std::function<void()>>> cases{
             {"no-room-for-the-backup", [&] { refused("no-backup", rating, false, backupBytesOf(rating, false) / 2, full); }},
             {"last-byte", [&] { refused("last-byte", rating, false, 0, full); }},
             {"last-byte-playlist", [&] { refused("last-byte-playlist", playlistAdd, true, 0, full); }},
             {"last-byte-settings", [&] { refused("last-byte-settings", settings, false, 0, full); }},
             {"free-up-space-zero", freeUpSpaceAtZero},
             {"old-backups-zero", oldBackupsAtZero},
             {"kept-analyses-zero", keptAnalysesAtZero},
             {"mixed-zero", mixedAtZero},
             {"free-up-with-staged-zero", freeUpWithStagedAtZero},
             {"staged-saves-after-free-up", stagedSavesAfterFreeUp},
             {"free-up-spares-staged-reference", freeUpSparesStagedReference},
             {"free-up-spares-restore-source", freeUpSparesRestoreSource},
             {"free-up-staged-cut-off", freeUpStagedCutOff},
             {"free-up-pulled-save-all", freeUpPulledThenSaveAll},
             {"free-up-list-grew", freeUpAfterListGrew},
             {"half-removed-record", halfRemovedRecord},
             {"free-up-spares-relink-kept", freeUpSparesRelinkKept},
             {"free-up-spares-relocate-kept", freeUpSparesRelocateKept},
             {"free-up-spares-staged-analyses", freeUpSparesStagedAnalyses},
             {"free-up-discard-waiting", [] { freeUpDiscardWhileWaiting(true); }},
             {"other-discard-waiting", [] { freeUpDiscardWhileWaiting(false); }},
             {"part-not-kept", partNotKeptPastABusySave},
             {"free-up-held-save", freeUpPartThroughHeldSave},
             {"free-up-ticked-while-owed", ticksAfterAnOwedSaveTakeItBack},
             {"unnamed-save-owed", unnamedSaveDuringOwed},
             {"part-discard-signal", partDiscardTellsItsOwnPage},
             {"carry-on-part", carryOnSavesThePart},
             {"refused-part", refusedPartSummary},
             {"free-up-own-count", freeUpCountsItsOwn},
             {"earlier-save-zero", earlierSaveAtZero},
             {"earlier-failure-zero", earlierSaveThenFailureAtZero},
             {"earlier-cut-off-zero", earlierCutOffAtZero},
             {"earlier-save-stays-zero", [] { earlierUndoStays(false); }},
             {"earlier-cut-off-stays-zero", [] { earlierUndoStays(true); }},
             {"said-before-save", saidBeforeSave},
             {"tight-rating", [&] { tight("tight-rating", rating, false); }},
             {"tight-playlist", [&] { tight("tight-playlist", playlistAdd, true); }},
             // Enough to put it back, not with the backup as well: a playlist
             // edit makes its backup while it is applied only with room for
             // both. One more file may be counted than the edit declares.
             {"playlist-not-both",
              [&] {
                  const std::uint64_t record = backupBytesOf(playlistAdd, true);
                  constexpr std::uint64_t OneMore = 128 * Kib;
                  check(record > OneMore + 32 * Kib, "the backup is large enough to tell the two apart");
                  refused("not-both", playlistAdd, true, neededFor(playlistAdd) + OneMore + (record - OneMore) / 2, shortOfRoom);
              }},
             {"enough-room-rating", [] { enoughRoom("enough-rating", rating); }},
             {"enough-room-align", [] { enoughRoom("enough-align", align); }},
             {"just-enough", [] { boundary(0); }},
             {"one-byte-short", [] { boundary(1); }},
             {"tight-rest-of-a-batch",
              [&] {
                  // Its backup is made as it is applied, so this room is for
                  // that as well.
                  const Make rest = [](const Stick &stick) -> std::unique_ptr<PendingChange> {
                      return std::make_unique<RestOfABatch>(stick.engineQ(), Playlist, 1, std::vector<std::string>{Playlist});
                  };
                  refused("rest", rest, false, backupBytesOf(rest, false) + beside(ForAJournalOnly), shortOfRoom);
              }},
             {"onelibrary-tracks", manyOneLibraryTracks},
             {"small-onelibrary", smallOneLibrary},
             {"covers-in-database", coversInDatabase},
             {"leftover-wal", leftoverWal},
             {"asked-ahead", askedAhead},
             {"not-level", notLevel},
             {"sync-export-pdb", syncCountsExportPdb},
             {"late-file", lateFile},
             {"new-files", newFiles},
             {"room-for-the-largest", roomForTheLargest},
             {"many-files", [] { manyFiles("many-files", Block); }},
             {"many-files-large-clusters", [] { manyFiles("many-files-large", 128 * Kib); }},
             {"second-half", secondHalf},
             {"fits", fits},
             {"undo-fits", undoFits},
             {"filled-rating-undo", [] { filledMeanwhile("filled-rating-undo", rating, false, false); }},
             {"filled-rating-carry-on", [] { filledMeanwhile("filled-rating-carry-on", rating, false, true); }},
             {"filled-playlist-undo", [] { filledMeanwhile("filled-playlist-undo", playlistAdd, true, false); }},
             {"filled-playlist-carry-on", [] { filledMeanwhile("filled-playlist-carry-on", playlistAdd, true, true); }},
             {"smallest-room", [] { smallestRoom("smallest-room", memoryCue, false); }}};
    if (!rigFixture.empty()) {
        cases.emplace_back("smallest-room-rig", [] { smallestRoom("smallest-room-rig", memoryCue, true); });
    }
    for (const auto &[name, run] : cases) {
        if (only && name != only) {
            continue;
        }
        const int before = failures;
        run();
        ++ran;
        std::cout << name << (failures == before ? ": passed" : ": FAILED") << std::endl;
    }
    check(ran > 0, "a case of that name");
    fs::remove_all(scratch);
    return failures == 0 ? 0 : 1;
}
