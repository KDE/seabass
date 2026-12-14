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

#include <QCoreApplication>
#include <QSignalSpy>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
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
        const fs::path sidecar = fs::path(db.native() + suffix);
        if (fs::exists(sidecar)) {
            std::cerr << "left beside the catalog: " << pathToUtf8(sidecar) << std::endl;
        }
        assert(!fs::exists(sidecar));
    }
}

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
        LibraryCatalogCache::realMtimeForTesting());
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
        assert(!cache.refreshPlaylists("rekordbox", nowhere) && "nothing held: nothing to refresh");
        cache.tracksFor("rekordbox", nowhere);
        assert(scans == 1);
        const auto invalidations = cache.invalidationCount("rekordbox", nowhere);
        assert(!cache.refreshPlaylists("rekordbox", nowhere) && "a catalog that cannot be read");
        assert(cache.invalidationCount("rekordbox", nowhere) > invalidations);
        cache.tracksFor("rekordbox", nowhere);
        assert(scans == 2 && "and the next read is a whole one");
        std::cout << "case 4 (refreshPlaylists falls back to a whole re-read) OK\n";
    }

    fs::remove_all(scratch);
    return 0;
}
