// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// After a save, what the catalog cache reads again, with the real edit
// session on a copy of the fixture:
//
//   playlist_refresh_after_save_test <tests/fixtures/one_stick_two_catalogs>
//
// 1. A save of playlist edits only re-reads the playlists of rekordbox,
//    OneLibrary and Engine onto the tracks held: no catalog pass runs, the
//    rows are those held before, their playlists are what a whole read
//    finds, and the playlist tree Browse shows holds the new playlist.
//    No -wal or -shm is left beside the catalogs.
// 2. A save with a track edit re-reads every catalog it wrote whole, and
//    the edit shows.
// 3. A save with a track edit and a playlist edit re-reads whole too.
// 4. refreshPlaylists() with nothing held, or a catalog it cannot read,
//    falls back to a whole re-read.
// 5. A catalog rewritten from outside before a playlist-only save is not
//    refreshed (its entry no longer matched the file when the save began)
//    but re-read whole, and the outside change shows. The others refresh.
// 6. The refresh reads off the calling thread: the save finishes while
//    the read is held up, a tracksFor() meanwhile waits for it rather
//    than serving the old playlists or a pass, and then gets the new ones;
//    Engine's date is pinned across the save, as on FAT's two-second
//    clock, so the wait cannot lean on the date having moved.
// 7. An invalidation during the read wins: the result is dropped and the
//    catalog read again whole.
// 8. A save that starts during the read wins: it waits for the read to
//    let go of the files, the read is dropped, and the catalog read again
//    whole with both saves' playlists.
// 9. A save that fails halfway invalidates every catalog it touched, a
//    playlist-only one too, and refreshes none.
// 10. A prefetch the save kept out, which runs again as the save lets go
//     of the stick, waits for the refresh: a playlist-only save causes no
//     catalog pass at all, not one the refresh then throws away.
// 11. A change that edits a playlist and says it writes other rows too
//     (PendingChange::writesRows()) has its catalogs read again whole, not
//     only their playlists, and its save does not take the path a save of
//     playlist edits alone takes (SaveContext::playlistEditsOnly()).
// 12. A follow-up of the cache that throws once the changes landed leaves
//     the save reported as done, and with a prefetch parked on a claimed
//     catalog, the worker itself releases every claim and wakes it: both
//     are looked at as onSaveFinished() takes the result, before its own
//     invalidation could do it. Then the catalogs are read again whole.
// 13. One that throws with its claims taken and the reads still held off
//     lets the claims go before the reads, so no prefetch run again then
//     finds one.
// 14. A save and a refresh of the same stick do not wait for each other
//     where reads hold up writes (Windows, #271).

#include <QCoreApplication>
#include <QSignalSpy>

#include <algorithm>
#include <cassert>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <sqlite3.h>

#include "application/prefetch_registry.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "fixture_copy.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using Detail = LibraryCatalogCache::Detail;

namespace
{

const std::vector<std::string> Formats = {"rekordbox", "onelibrary", "engine"};

template <typename Object, typename Signal>
bool waitFor(Object *object, Signal signal, const std::function<bool()> &done)
{
    QSignalSpy spy(object, signal);
    for (int i = 0; i < 12 && !done(); ++i) {
        spy.wait(5000);
    }
    return done();
}

QVariantMap saveNow(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    assert(summary.value(QStringLiteral("error")).toString().isEmpty());
    return summary;
}

// A track's playlists, comparable: name, position and id.
std::set<std::tuple<std::string, int, std::uint32_t>> playlistsOf(const domain::Track &track)
{
    std::set<std::tuple<std::string, int, std::uint32_t>> out;
    for (const auto &m : track.playlists) {
        out.emplace(m.name, m.position, m.playlistId);
    }
    return out;
}

std::map<std::string, domain::Track> bySourceId(const std::vector<domain::Track> &tracks)
{
    std::map<std::string, domain::Track> out;
    for (const auto &t : tracks) {
        out.emplace(t.sourceId, t);
    }
    return out;
}

// What a refresh must leave as it was: the row and what was read for it.
void expectSameRow(const domain::Track &a, const domain::Track &b)
{
    assert(a.sourceId == b.sourceId && a.format == b.format);
    assert(a.title == b.title && a.artist == b.artist && a.filePath == b.filePath);
    assert(a.comment == b.comment && a.rating == b.rating && a.bpm == b.bpm);
    assert(a.cues.size() == b.cues.size() && a.cueLists == b.cueLists);
    assert(a.fileSizeBytes == b.fileSizeBytes && a.artworkPath == b.artworkPath);
}

void expectNoSidecars(const fs::path &db)
{
    for (const char *suffix : {"-wal", "-shm", "-journal"}) {
        const fs::path sidecar = fs::path(db).concat(suffix);
        if (fs::exists(sidecar)) {
            std::cerr << "left beside the catalog: " << pathToUtf8(sidecar) << std::endl;
        }
        assert(!fs::exists(sidecar));
    }
}

// Holds the memberships read until opened, counting the reads begun.
struct Gate
{
    std::mutex mutex;
    std::condition_variable cv;
    bool open = true;
    int entered = 0;

    void close()
    {
        const std::lock_guard<std::mutex> lock(mutex);
        open = false;
        entered = 0;
    }
    void release()
    {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
    void pass()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++entered;
        cv.notify_all();
        cv.wait(lock, [this] { return open; });
    }
    bool waitEntered(int count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(30), [&] { return entered >= count; });
    }
    int enteredNow()
    {
        const std::lock_guard<std::mutex> lock(mutex);
        return entered;
    }
};

bool sqlExec(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(handle);
        return false;
    }
    char *message = nullptr;
    const bool ok = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok) {
        std::cerr << sql << ": " << (message ? message : "") << "\n";
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    return ok;
}

// A playlist-only change of all three catalogs that fails when applied,
// after the changes staged before it have written.
class FailsHalfway final : public PendingChange
{
public:
    explicit FailsHalfway(QString owner)
        : m_owner(std::move(owner))
    {
    }
    QString id() const override { return QStringLiteral("test:fails-halfway"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("fails halfway"); }
    QString unit() const override { return QStringLiteral("playlists"); }
    QString playlistEdited() const override { return QStringLiteral("Refresh Failing"); }
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override
    {
        return {QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::failure(QStringLiteral("made to fail")); }

private:
    QString m_owner;
};

// A playlist-only change of all three catalogs that writes nothing and,
// while the save holds the stick, has `during` ask for prefetches: the
// save keeps them out, and they run again once it lets go.
class PrefetchesMidSave final : public PendingChange
{
public:
    PrefetchesMidSave(QString owner, std::function<void()> during)
        : m_owner(std::move(owner))
        , m_during(std::move(during))
    {
    }
    QString id() const override { return QStringLiteral("test:prefetches-mid-save"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("prefetches mid save"); }
    QString unit() const override { return QStringLiteral("playlists"); }
    QString playlistEdited() const override { return QStringLiteral("Refresh Rerun"); }
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override
    {
        return {QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    }
    ChangeOutcome apply(SaveContext &) override
    {
        m_during();
        return ChangeOutcome::success();
    }

private:
    QString m_owner;
    std::function<void()> m_during;
};

// A change of all three catalogs that edits a playlist and says it
// writes other rows too (it writes nothing at all here): it must be read
// whole after the save like any track edit, not only have its playlists
// re-read.
class EditsPlaylistAndRows final : public PendingChange
{
public:
    EditsPlaylistAndRows(QString owner, std::map<std::string, bool> &playlistEditsOnly)
        : m_owner(std::move(owner))
        , m_playlistEditsOnly(playlistEditsOnly)
    {
    }
    QString id() const override { return QStringLiteral("test:edits-playlist-and-rows"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("edits a playlist and rows"); }
    QString unit() const override { return QStringLiteral("playlists"); }
    QString playlistEdited() const override { return QStringLiteral("Refresh Rows"); }
    bool writesRows() const override { return true; }
    QStringList formatsTouched() const override
    {
        return {QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        for (const QString &format : formatsTouched()) {
            m_playlistEditsOnly[format.toStdString()] = ctx.playlistEditsOnly(format.toStdString());
        }
        return ChangeOutcome::success();
    }

private:
    QString m_owner;
    std::map<std::string, bool> &m_playlistEditsOnly;
};

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: playlist_refresh_after_save_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "playlist_refresh_after_save_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "stick";
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
    assert(!ec);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive, ec);
    assert(!ec);
    const QString pioneer = pathToQString(stick / "PIONEER");
    const QString engine = pathToQString(stick / "Engine Library");
    const std::map<std::string, std::string> pathOf = {{"rekordbox", pathToUtf8(stick / "PIONEER")},
                                                       {"onelibrary", pathToUtf8(stick / "PIONEER")},
                                                       {"engine", pathToUtf8(stick / "Engine Library")}};
    const fs::path oneLibraryDb = stick / "PIONEER" / "rekordbox" / "exportLibrary.db";
    const fs::path engineDb = stick / "Engine Library" / "Database2" / "m.db";
    assert(fs::exists(oneLibraryDb) && fs::exists(engineDb));

    // The cache the session invalidates or refreshes, counting the passes
    // it runs per catalog.
    std::map<std::string, int> passes;
    std::mutex counting;
    const auto real = LibraryCatalogCache::realStageForTesting();
    // A date pinned per format stands in for a FAT stick's clock. FAT
    // keeps a file's modification time in two-second steps, so a save that
    // lands in the same step as the read before it leaves the catalog's
    // date exactly as the cache holds it: the date cannot tell a reader the
    // file changed. Pinning makes that happen on every run, not only when
    // the timing falls that way, and on ext4 or tmpfs scratch too, whose
    // dates move by the nanosecond.
    const auto realMtime = LibraryCatalogCache::realMtimeForTesting();
    std::map<std::string, std::chrono::system_clock::time_point> pinnedMtime;
    std::mutex pinning;
    LibraryCatalogCache counted(
        [&](Detail stage, const std::string &format, const std::string &path, std::vector<domain::Track> &tracks,
            LibraryCatalogCache::StageNotes &notes, application::ProgressReporter &progress,
            application::CancellationToken cancel) {
            {
                const std::lock_guard<std::mutex> lock(counting);
                ++passes[format];
            }
            real(stage, format, path, tracks, notes, progress, cancel);
        },
        [&](const std::string &format, const std::string &path) {
            {
                const std::lock_guard<std::mutex> lock(pinning);
                const auto pinned = pinnedMtime.find(format);
                if (pinned != pinnedMtime.end()) {
                    return pinned->second;
                }
            }
            return realMtime(format, path);
        });
    LibraryCatalogCache::setInstanceForTesting(&counted);
    const auto passCount = [&](const std::string &format) {
        const std::lock_guard<std::mutex> lock(counting);
        return passes[format];
    };
    const auto wholeRead = [&](const std::string &format) {
        LibraryCatalogCache fresh(LibraryCatalogCache::realStageForTesting(), LibraryCatalogCache::realMtimeForTesting());
        return fresh.tracksFor(format, pathOf.at(format), Detail::Full);
    };

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    assert(session);
    session->setLibraryPaths(pioneer, engine);

    // Browse has read every catalog in full.
    std::map<std::string, std::vector<domain::Track>> held;
    for (const auto &format : Formats) {
        held[format] = counted.tracksFor(format, pathOf.at(format), Detail::Full);
        assert(!held[format].empty());
    }
    // A file all three catalogs hold (the fixture carries no audio).
    std::string file;
    for (const auto &candidate : held["rekordbox"]) {
        const auto holds = [&](const std::string &format) {
            return std::any_of(held[format].begin(), held[format].end(),
                               [&](const domain::Track &t) { return t.filePath == candidate.filePath; });
        };
        if (!candidate.filePath.empty() && holds("onelibrary") && holds("engine")) {
            file = candidate.filePath;
            break;
        }
    }
    assert(!file.empty() && "the fixture has a file in all three catalogs");
    const QStringList all = {QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

    // 1.
    {
        const std::string playlist = "Refresh Probe";
        std::map<std::string, std::uint64_t> invalidations;
        std::map<std::string, int> passesBefore;
        for (const auto &format : Formats) {
            invalidations[format] = counted.invalidationCount(format, pathOf.at(format));
            passesBefore[format] = passCount(format);
        }
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all, 2)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        const QVariantMap summary = saveNow(session);
        assert(summary.value(QStringLiteral("written")).toInt() >= 2);

        for (const auto &format : Formats) {
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) == passesBefore[format] && "no catalog pass after a playlist-only save");
            assert(counted.invalidationCount(format, pathOf.at(format)) == invalidations[format]
                   && "the entry is refreshed, not dropped");
            // The rows held before, with the playlists a whole read finds.
            const auto before = bySourceId(held[format]);
            const auto whole = bySourceId(wholeRead(format));
            assert(after.size() == before.size() && whole.size() == before.size());
            bool member = false;
            for (const auto &track : after) {
                expectSameRow(track, before.at(track.sourceId));
                assert(playlistsOf(track) == playlistsOf(whole.at(track.sourceId)));
                if (track.filePath == file) {
                    for (const auto &m : track.playlists) {
                        member = member || m.name == playlist;
                    }
                }
            }
            assert(member && "the track added shows in the playlist");
            // The tree Browse lists beside the tracks.
            const auto tree = playlistPathsIn(format, pathOf.at(format));
            assert(tree.error.empty());
            assert(std::find(tree.paths.begin(), tree.paths.end(), playlist) != tree.paths.end());
            held[format] = after;
        }
        expectNoSidecars(oneLibraryDb);
        expectNoSidecars(engineDb);
        std::cout << "case 1 (a playlist-only save refreshes the playlists of all three catalogs, rows kept) OK\n";
    }

    // 2.
    {
        const std::string text = "refresh probe comment";
        auto edit = std::make_unique<TrackFieldEditChange>(pioneer, engine, file, "T",
                                                           TrackFieldValue{TrackField::Comment, std::nullopt, text},
                                                           findTrackRows(pioneer, engine, file));
        const QStringList touched = edit->formatsTouched();
        std::cout << "  the comment edit writes " << touched.join(QStringLiteral(", ")).toStdString() << std::endl;
        assert(touched.size() == 3 && "the file is in all three catalogs");
        std::map<std::string, std::uint64_t> invalidations;
        std::map<std::string, int> passesBefore;
        for (const auto &format : Formats) {
            invalidations[format] = counted.invalidationCount(format, pathOf.at(format));
            passesBefore[format] = passCount(format);
        }
        assert(session->stage(std::move(edit)));
        saveNow(session);
        for (const QString &q : touched) {
            const std::string format = q.toStdString();
            assert(counted.invalidationCount(format, pathOf.at(format)) > invalidations[format]
                   && "a track edit re-reads the catalog whole");
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > passesBefore[format]);
            bool shown = false;
            for (const auto &track : after) {
                shown = shown || (track.filePath == file && track.comment == text);
            }
            assert(shown && "the edit shows");
            held[format] = after;
        }
        std::cout << "case 2 (a track edit re-reads the catalogs it wrote) OK\n";
    }

    // 3.
    {
        const std::string text = "refresh probe mixed";
        auto edit = std::make_unique<TrackFieldEditChange>(pioneer, engine, file, "T",
                                                           TrackFieldValue{TrackField::Comment, std::nullopt, text},
                                                           findTrackRows(pioneer, engine, file));
        const QStringList touched = edit->formatsTouched();
        std::map<std::string, std::uint64_t> invalidations;
        for (const auto &format : Formats) {
            invalidations[format] = counted.invalidationCount(format, pathOf.at(format));
        }
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, "Refresh Mixed", all)));
        assert(session->stage(std::move(edit)));
        saveNow(session);
        for (const QString &q : touched) {
            const std::string format = q.toStdString();
            assert(counted.invalidationCount(format, pathOf.at(format)) > invalidations[format]
                   && "a save with a track edit re-reads whole");
            bool shown = false;
            for (const auto &track : counted.tracksFor(format, pathOf.at(format), Detail::Full)) {
                shown = shown || (track.filePath == file && track.comment == text);
            }
            assert(shown);
        }
        for (const auto &format : Formats) {
            const auto tree = playlistPathsIn(format, pathOf.at(format));
            assert(std::find(tree.paths.begin(), tree.paths.end(), "Refresh Mixed") != tree.paths.end());
        }
        std::cout << "case 3 (a save with a track edit and a playlist edit re-reads whole) OK\n";
    }

    // The memberships the refreshes read, counted, held up at the gate
    // while it is closed, and with `poisoned` set read as none at all.
    Gate gate;
    std::atomic<int> membershipReads{0};
    std::atomic<bool> poisoned{false};
    const auto realMemberships = LibraryCatalogCache::realMembershipsForTesting();
    counted.setMembershipsFnForTesting([&](const std::string &format, const std::string &path) {
        ++membershipReads;
        gate.pass();
        if (poisoned) {
            return LibraryCatalogCache::Memberships{};
        }
        return realMemberships(format, path);
    });
    struct Before
    {
        std::map<std::string, std::uint64_t> invalidations;
        std::map<std::string, int> passes;
    };
    const auto snapshot = [&] {
        Before before;
        for (const auto &format : Formats) {
            before.invalidations[format] = counted.invalidationCount(format, pathOf.at(format));
            before.passes[format] = passCount(format);
        }
        return before;
    };
    // The catalog as the cache serves it, against a whole read: the same
    // playlists on every track, and the playlist named on the file.
    const auto expectPlaylistsAsWhole = [&](const std::string &format, const std::vector<domain::Track> &served,
                                            const std::string &playlist) {
        const auto whole = bySourceId(wholeRead(format));
        assert(served.size() == whole.size());
        bool member = false;
        for (const auto &track : served) {
            assert(playlistsOf(track) == playlistsOf(whole.at(track.sourceId)));
            if (track.filePath == file) {
                for (const auto &m : track.playlists) {
                    member = member || m.name == playlist;
                }
            }
        }
        assert(member && "the playlist shows on the track");
    };
    const auto holdEverything = [&] {
        counted.waitUntilRefreshesIdle();
        for (const auto &format : Formats) {
            held[format] = counted.tracksFor(format, pathOf.at(format), Detail::Full);
        }
    };

    // 5.
    {
        holdEverything();
        const std::string outside = "refresh probe outside";
        const domain::Track target = held["engine"].front();
        assert(target.comment != outside);
        assert(sqlExec(engineDb, "UPDATE Track SET comment = '" + outside + "' WHERE id = " + target.sourceId + ";"));
        // Dated past what the cache holds, whatever the clock's grain.
        fs::last_write_time(engineDb, fs::last_write_time(engineDb) + std::chrono::seconds(2));
        const Before before = snapshot();
        const std::string playlist = "Refresh Outside";
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        saveNow(session);
        counted.waitUntilRefreshesIdle();
        assert(counted.invalidationCount("engine", pathOf.at("engine")) > before.invalidations.at("engine")
               && "the catalog rewritten from outside is not refreshed");
        const auto engineAfter = counted.tracksFor("engine", pathOf.at("engine"), Detail::Full);
        assert(passCount("engine") > before.passes.at("engine") && "but read again whole");
        bool shown = false;
        for (const auto &track : engineAfter) {
            shown = shown || (track.sourceId == target.sourceId && track.comment == outside);
        }
        assert(shown && "and the outside change shows");
        expectPlaylistsAsWhole("engine", engineAfter, playlist);
        for (const std::string format : {"rekordbox", "onelibrary"}) {
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(counted.invalidationCount(format, pathOf.at(format)) == before.invalidations.at(format));
            assert(passCount(format) == before.passes.at(format) && "the catalogs nobody else wrote refresh");
            expectPlaylistsAsWhole(format, after, playlist);
        }
        std::cout << "case 5 (a catalog rewritten from outside before the save is read whole, not refreshed) OK\n";
    }

    // 6.
    {
        holdEverything();
        const Before before = snapshot();
        const int readsBefore = membershipReads;
        const std::string playlist = "Refresh Gate";
        // Engine's date stays where it was across the save, as on FAT: the
        // date alone does not tell a read the entry is being refreshed.
        {
            const std::lock_guard<std::mutex> lock(pinning);
            pinnedMtime["engine"] = realMtime("engine", pathOf.at("engine"));
        }
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        gate.close();
        // Finished, and on this thread, while every read is held up.
        saveNow(session);
        assert(gate.waitEntered(3) && "a read per catalog");
        assert(membershipReads == readsBefore + 3);
        std::atomic<bool> served{false};
        std::vector<domain::Track> got;
        std::thread reader([&] {
            got = counted.tracksFor("engine", pathOf.at("engine"), Detail::Full);
            served = true;
        });
        bool waited = false;
        for (int i = 0; i < 1000 && !waited; ++i) {
            waited = counted.waitingCallers() > 0;
            if (!waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        assert(waited && "a tracksFor() during the refresh waits for it");
        assert(!served && "and serves nothing meanwhile");
        gate.release();
        reader.join();
        counted.waitUntilRefreshesIdle();
        expectPlaylistsAsWhole("engine", got, playlist);
        for (const auto &format : Formats) {
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(counted.invalidationCount(format, pathOf.at(format)) == before.invalidations.at(format));
            assert(passCount(format) == before.passes.at(format) && "no pass ran beside the refresh");
            expectPlaylistsAsWhole(format, after, playlist);
        }
        {
            const std::lock_guard<std::mutex> lock(pinning);
            pinnedMtime.clear();
        }
        std::cout << "case 6 (the refresh reads off the calling thread, and a read meanwhile waits for it) OK\n";
    }

    // 7.
    {
        holdEverything();
        const Before before = snapshot();
        const std::string playlist = "Refresh Dropped";
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        gate.close();
        saveNow(session);
        assert(gate.waitEntered(3));
        // Invalidated mid-read, and read again whole at once; the result
        // still to come is a wrong one, which must not land on it.
        counted.invalidate("engine", pathOf.at("engine"));
        const auto whole = counted.tracksFor("engine", pathOf.at("engine"), Detail::Full);
        assert(passCount("engine") > before.passes.at("engine"));
        poisoned = true;
        gate.release();
        counted.waitUntilRefreshesIdle();
        poisoned = false;
        assert(counted.invalidationCount("engine", pathOf.at("engine")) == before.invalidations.at("engine") + 1
               && "the dropped result invalidates nothing more");
        const int passesNow = passCount("engine");
        const auto after = counted.tracksFor("engine", pathOf.at("engine"), Detail::Full);
        assert(passCount("engine") == passesNow && "the whole read stands");
        expectPlaylistsAsWhole("engine", whole, playlist);
        expectPlaylistsAsWhole("engine", after, playlist);
        // The other two took the wrong result: nothing invalidated them.
        // Read whole again for the cases after this one.
        for (const std::string format : {"rekordbox", "onelibrary"}) {
            counted.invalidate(format, pathOf.at(format));
        }
        std::cout << "case 7 (an invalidation during the read wins, the result is dropped) OK\n";
    }

    // 8.
    {
        holdEverything();
        const Before before = snapshot();
        const std::string first = "Refresh First";
        const std::string second = "Refresh Second";
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, first, all)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, first, file, QStringLiteral("T"), all)));
        gate.close();
        saveNow(session);
        assert(gate.waitEntered(3));
        assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, second, all)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, second, file, QStringLiteral("T"), all)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        // The second save waits for the reads to let go of the stick.
        assert(waitFor(session, &LibraryEditSession::writeProgressChanged, [&] {
            return session->writeLabel().startsWith(QStringLiteral("Waiting for Seabass to finish reading"));
        }));
        assert(finished.isEmpty());
        gate.release();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(finished.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        counted.waitUntilRefreshesIdle();
        for (const auto &format : Formats) {
            assert(counted.invalidationCount(format, pathOf.at(format)) > before.invalidations.at(format)
                   && "the refresh the save stopped is dropped");
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > before.passes.at(format) && "and the catalog read again whole");
            expectPlaylistsAsWhole(format, after, first);
            expectPlaylistsAsWhole(format, after, second);
        }
        std::cout << "case 8 (a save starting during the read wins, the catalogs are read whole) OK\n";
    }

    // 9.
    {
        holdEverything();
        const Before before = snapshot();
        const int readsBefore = membershipReads;
        auto create = std::make_unique<CreatePlaylistChange>(pioneer, engine, "Refresh Failing", all);
        const QString owner = create->owner();
        assert(session->stage(std::move(create)));
        assert(session->stage(std::make_unique<FailsHalfway>(owner)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(!finished.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        counted.waitUntilRefreshesIdle();
        assert(membershipReads == readsBefore && "a failed save refreshes nothing");
        for (const auto &format : Formats) {
            assert(counted.invalidationCount(format, pathOf.at(format)) > before.invalidations.at(format)
                   && "a failed save invalidates every catalog it touched");
            counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > before.passes.at(format));
            const auto tree = playlistPathsIn(format, pathOf.at(format));
            assert(std::find(tree.paths.begin(), tree.paths.end(), "Refresh Failing") == tree.paths.end());
        }
        session->discard();
        std::cout << "case 9 (a save failing halfway invalidates every catalog it touched, refreshes none) OK\n";
    }

    // 10.
    {
        holdEverything();
        counted.waitUntilPrefetchIdle();
        const Before before = snapshot();
        const int readsBefore = membershipReads;
        const std::string playlist = "Refresh Rerun";
        auto create = std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all);
        const QString owner = create->owner();
        assert(session->stage(std::move(create)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        std::atomic<bool> askedMidSave{false};
        // A prefetch of the test's own, kept out like the cache's: its rerun
        // is called on the save's worker as the save lets the reads go
        // (PrefetchRegistry::leaveWrite()), the very moment the cache's runs
        // owed are queued, and looks whether the catalog is claimed by
        // then. Without racing a thread, unlike the parked check below.
        const int testOwner = 0;
        std::map<std::string, bool> claimedAtRerun;
        std::vector<application::PrefetchRegistry::Ticket> keptOut;
        assert(session->stage(std::make_unique<PrefetchesMidSave>(owner, [&] {
            for (const auto &format : Formats) {
                keptOut.push_back(application::PrefetchRegistry::instance().begin(
                    pathOf.at(format), application::CancellationToken::none(), &testOwner, "test\n" + format,
                    [&, format] { claimedAtRerun[format] = counted.refreshClaimedForTesting(format, pathOf.at(format)); }));
                assert(!keptOut.back().admitted());
            }
            for (const auto &format : Formats) {
                counted.prefetch(format, pathOf.at(format));
            }
            // Taken up and kept out: no pass, a run owed for later.
            counted.waitUntilPrefetchIdle();
            askedMidSave = true;
        })));
        // Hold the worker between letting the reads go and starting the
        // refreshes until a run owed has parked on a claimed catalog, so the
        // run always gets there first rather than only when it loses the
        // race to the refresh. A run that reads the catalog whole instead
        // never parks, and is caught by the pass count below (10 s cap, for
        // a loaded runner; it parks in milliseconds).
        bool parked = false;
        LibraryEditSession::setFollowUpHookForTesting([&](LibraryEditSession::FollowUpPoint point) {
            if (point != LibraryEditSession::FollowUpPoint::ReadsLeft) {
                return;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!(parked = counted.waitingCallers() > 0) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        saveNow(session);
        LibraryEditSession::setFollowUpHookForTesting({});
        assert(askedMidSave);
        assert(parked && "a prefetch run again during the save's follow-up waits on the claimed catalog");
        application::PrefetchRegistry::instance().forgetOwner(&testOwner);
        keptOut.clear();
        for (const auto &format : Formats) {
            assert(claimedAtRerun.count(format) && "the save ran the prefetch it kept out again");
            assert(claimedAtRerun.at(format) && "claimed before the save lets the reads go");
        }
        // The runs owed start as the save lets go; then wait for all of it.
        counted.waitUntilRefreshesIdle();
        counted.waitUntilPrefetchIdle();
        counted.waitUntilRefreshesIdle();
        assert(membershipReads == readsBefore + 3 && "a refresh per catalog");
        for (const auto &format : Formats) {
            if (passCount(format) != before.passes.at(format)) {
                std::cerr << format << ": " << passCount(format) - before.passes.at(format)
                          << " catalog pass(es) after a playlist-only save\n";
            }
            assert(passCount(format) == before.passes.at(format)
                   && "the prefetch run again after the save waits for the refresh, no full read");
            assert(counted.invalidationCount(format, pathOf.at(format)) == before.invalidations.at(format));
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) == before.passes.at(format));
            expectPlaylistsAsWhole(format, after, playlist);
        }
        std::cout << "case 10 (a prefetch run again after a playlist-only save waits for the refresh, no full read) OK\n";
    }

    // 11.
    {
        holdEverything();
        counted.waitUntilPrefetchIdle();
        const Before before = snapshot();
        const int readsBefore = membershipReads;
        const std::string playlist = "Refresh Rows";
        auto create = std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all);
        const QString owner = create->owner();
        assert(session->stage(std::move(create)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        std::map<std::string, bool> playlistEditsOnly;
        assert(session->stage(std::make_unique<EditsPlaylistAndRows>(owner, playlistEditsOnly)));
        saveNow(session);
        for (const auto &format : Formats) {
            assert(playlistEditsOnly.count(format));
            assert(!playlistEditsOnly.at(format) && "a save with a change that writes rows is not playlist edits alone");
        }
        counted.waitUntilRefreshesIdle();
        counted.waitUntilPrefetchIdle();
        assert(membershipReads == readsBefore && "a change that wrote rows refreshes nothing");
        for (const auto &format : Formats) {
            assert(counted.invalidationCount(format, pathOf.at(format)) > before.invalidations.at(format)
                   && "a playlist edit that wrote rows invalidates the catalog");
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > before.passes.at(format) && "and it is read again whole");
            expectPlaylistsAsWhole(format, after, playlist);
        }
        std::cout << "case 11 (a playlist edit that also writes rows is read again whole) OK\n";
    }

    // 12.
    {
        holdEverything();
        counted.waitUntilPrefetchIdle();
        const Before before = snapshot();
        const int readsBefore = membershipReads;
        const std::string playlist = "Refresh Thrown";
        auto create = std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all);
        const QString owner = create->owner();
        assert(session->stage(std::move(create)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        // Prefetches kept out by the save, as in case 10: one of them parks
        // on a claimed catalog once the reads go.
        assert(session->stage(std::make_unique<PrefetchesMidSave>(owner, [&] {
            for (const auto &format : Formats) {
                counted.prefetch(format, pathOf.at(format));
            }
            counted.waitUntilPrefetchIdle();
        })));
        // Thrown after the claims and after the reads went, with a reader
        // parked: what was claimed has to be let go, or it waits for good.
        // Looked at again as onSaveFinished() takes the result, before it
        // invalidates anything itself: by then the worker alone must have
        // released every claim and woken the reader. (Its wake is waited
        // for there, 10 s cap; left parked, it stays parked until
        // onSaveFinished() goes on, so the cap runs out.)
        bool parked = false;
        std::map<std::string, bool> claimedWhenThrown;
        std::map<std::string, bool> claimedAtFinish;
        bool wokeBeforeFinish = false;
        LibraryEditSession::setFollowUpHookForTesting([&](LibraryEditSession::FollowUpPoint point) {
            const auto waitUntil = [](const std::function<bool()> &done) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (!done() && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return done();
            };
            if (point == LibraryEditSession::FollowUpPoint::ReadsLeft) {
                parked = waitUntil([&] { return counted.waitingCallers() > 0; });
                for (const auto &format : Formats) {
                    claimedWhenThrown[format] = counted.refreshClaimedForTesting(format, pathOf.at(format));
                }
                throw std::runtime_error("follow-up failed");
            }
            if (point == LibraryEditSession::FollowUpPoint::SaveFinished) {
                for (const auto &format : Formats) {
                    claimedAtFinish[format] = counted.refreshClaimedForTesting(format, pathOf.at(format));
                }
                wokeBeforeFinish = waitUntil([&] { return counted.waitingCallers() == 0; });
            }
        });
        // Reported done: the changes landed (saveNow() asserts no error).
        saveNow(session);
        LibraryEditSession::setFollowUpHookForTesting({});
        assert(session->pendingCount() == 0 && "every change landed and left the list");
        assert(parked && "a prefetch run again parked on a claimed catalog before the throw");
        assert(wokeBeforeFinish && "the worker woke the parked reader, not onSaveFinished()");
        for (const auto &format : Formats) {
            assert(claimedWhenThrown.at(format) && "the follow-up got as far as its claims");
            assert(claimedAtFinish.count(format) && !claimedAtFinish.at(format)
                   && "the worker released the claim before onSaveFinished()");
        }
        counted.waitUntilRefreshesIdle();
        counted.waitUntilPrefetchIdle();
        assert(membershipReads == readsBefore && "nothing refreshed");
        assert(counted.waitingCallers() == 0 && "no reader left parked");
        for (const auto &format : Formats) {
            assert(!counted.refreshClaimedForTesting(format, pathOf.at(format)) && "the claim released");
            assert(counted.invalidationCount(format, pathOf.at(format)) > before.invalidations.at(format)
                   && "and the catalog invalidated");
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > before.passes.at(format) && "read again whole");
            expectPlaylistsAsWhole(format, after, playlist);
        }
        std::cout << "case 12 (a follow-up that throws leaves the save done, the worker releases the claims and wakes "
                     "the parked reader) OK\n";
    }

    // 13.
    {
        holdEverything();
        counted.waitUntilPrefetchIdle();
        const Before before = snapshot();
        const std::string playlist = "Refresh Thrown Early";
        auto create = std::make_unique<CreatePlaylistChange>(pioneer, engine, playlist, all);
        const QString owner = create->owner();
        assert(session->stage(std::move(create)));
        assert(session->stage(
            std::make_unique<AddToPlaylistChange>(pioneer, engine, playlist, file, QStringLiteral("T"), all)));
        // A prefetch kept out by the save, as in case 10: its rerun sees
        // the cache at the moment the save lets the reads go.
        const int testOwner = 0;
        std::map<std::string, bool> claimedAtRerun;
        std::vector<application::PrefetchRegistry::Ticket> keptOut;
        assert(session->stage(std::make_unique<PrefetchesMidSave>(owner, [&] {
            for (const auto &format : Formats) {
                keptOut.push_back(application::PrefetchRegistry::instance().begin(
                    pathOf.at(format), application::CancellationToken::none(), &testOwner, "test\n" + format,
                    [&, format] { claimedAtRerun[format] = counted.refreshClaimedForTesting(format, pathOf.at(format)); }));
                assert(!keptOut.back().admitted());
            }
        })));
        // Thrown with the claims taken and the reads still held off: they
        // are let go first, then the reads, so no reader finds one.
        bool claimedWhenThrown = true;
        LibraryEditSession::setFollowUpHookForTesting([&](LibraryEditSession::FollowUpPoint point) {
            if (point != LibraryEditSession::FollowUpPoint::ClaimsTaken) {
                return;
            }
            for (const auto &format : Formats) {
                claimedWhenThrown = claimedWhenThrown && counted.refreshClaimedForTesting(format, pathOf.at(format));
            }
            throw std::runtime_error("follow-up failed");
        });
        saveNow(session);
        LibraryEditSession::setFollowUpHookForTesting({});
        application::PrefetchRegistry::instance().forgetOwner(&testOwner);
        keptOut.clear();
        assert(session->pendingCount() == 0);
        assert(claimedWhenThrown && "the follow-up got as far as its claims");
        counted.waitUntilRefreshesIdle();
        counted.waitUntilPrefetchIdle();
        assert(counted.waitingCallers() == 0);
        for (const auto &format : Formats) {
            assert(claimedAtRerun.count(format) && "the save let the reads go");
            assert(!claimedAtRerun.at(format) && "every claim let go before the reads");
            assert(counted.invalidationCount(format, pathOf.at(format)) > before.invalidations.at(format));
            const auto after = counted.tracksFor(format, pathOf.at(format), Detail::Full);
            assert(passCount(format) > before.passes.at(format));
            expectPlaylistsAsWhole(format, after, playlist);
        }
        std::cout << "case 13 (a follow-up that throws before the reads go lets its claims go first) OK\n";
    }
    counted.setMembershipsFnForTesting(nullptr);
    LibraryCatalogCache::setInstanceForTesting(nullptr);

    // 4.
    {
        int scans = 0;
        LibraryCatalogCache cache(
            [&](const std::string &, const std::string &, application::ProgressReporter &,
                application::CancellationToken) {
                ++scans;
                domain::Track t;
                t.sourceId = "1";
                return std::vector<domain::Track>{t};
            },
            [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; });
        const std::string nowhere = pathToUtf8(scratch / "nowhere");
        std::string whyNot;
        assert(!cache.refreshPlaylists("rekordbox", nowhere, cache.heldStamp("rekordbox", nowhere), &whyNot)
               && "nothing held: nothing to refresh");
        assert(!whyNot.empty());
        cache.tracksFor("rekordbox", nowhere);
        assert(scans == 1);
        // Held, but with no stamp from before the save.
        auto invalidations = cache.invalidationCount("rekordbox", nowhere);
        whyNot.clear();
        assert(!cache.refreshPlaylists("rekordbox", nowhere, LibraryCatalogCache::HeldStamp{}, &whyNot));
        assert(!whyNot.empty() && cache.invalidationCount("rekordbox", nowhere) > invalidations);
        cache.tracksFor("rekordbox", nowhere);
        assert(scans == 2 && "and the next read is a whole one");
        // Held and stamped, but the catalog cannot be read: the refresh
        // starts, fails on its thread, and invalidates.
        const auto stamp = cache.heldStamp("rekordbox", nowhere);
        assert(stamp.held);
        invalidations = cache.invalidationCount("rekordbox", nowhere);
        assert(cache.refreshPlaylists("rekordbox", nowhere, stamp));
        cache.waitUntilRefreshesIdle();
        assert(cache.invalidationCount("rekordbox", nowhere) > invalidations && "a catalog that cannot be read");
        cache.tracksFor("rekordbox", nowhere);
        assert(scans == 3 && "and the next read is a whole one");
        std::cout << "case 4 (refreshPlaylists falls back to a whole re-read) OK\n";
    }

    // 14. A save that starts while a refresh is about to open the database
    //     (#271): the refresh's read does not wait for the save, which
    //     waits for the refresh. Switched on here as on Windows.
    {
        using application::PrefetchRegistry;
        const bool byDefault = PrefetchRegistry::readsHoldUpWrites();
        PrefetchRegistry::setReadsHoldUpWritesForTesting(true);
        const std::string stick = pathToUtf8(scratch / "held stick");
        const std::string catalog = stick + "/PIONEER";
        LibraryCatalogCache cache(
            [&](const std::string &, const std::string &, application::ProgressReporter &,
                application::CancellationToken) { return std::vector<domain::Track>{domain::Track{}}; },
            [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; });
        std::atomic<bool> reading{false};
        std::atomic<bool> saving{false};
        std::atomic<bool> hung{false};
        application::CancellationToken patience;
        cache.setMembershipsFnForTesting([&](const std::string &, const std::string &path) {
            reading = true;
            while (!saving) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            // In its wait by now.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            // As the app's stickReadHold() does it.
            try {
                PrefetchRegistry::instance().beginRead(path, application::CancellationToken(), patience, true);
            } catch (const application::OperationCancelled &) {
                hung = true;
                throw;
            }
            return LibraryCatalogCache::Memberships{};
        });
        cache.tracksFor("rekordbox", catalog);
        assert(cache.refreshPlaylists("rekordbox", catalog, cache.heldStamp("rekordbox", catalog)));
        std::atomic<bool> over{false};
        std::thread watchdog([&] {
            for (int i = 0; i < 100 && !over; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!over) {
                patience.cancel();
                PrefetchRegistry::instance().wakeWriters();
            }
        });
        while (!reading) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        saving = true;
        {
            const auto write = PrefetchRegistry::instance().beginWrite(stick);
            assert(write.clear());
        }
        over = true;
        watchdog.join();
        cache.waitUntilRefreshesIdle();
        assert(!hung && "the refresh and the save waited for each other");
        PrefetchRegistry::setReadsHoldUpWritesForTesting(byDefault);
        std::cout << "case 14 (a refresh does not wait for the save that waits for it) OK\n";
    }

    fs::remove_all(scratch);
    return 0;
}
