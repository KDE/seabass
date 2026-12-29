// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cmath>
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <sqlite3.h>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/metadata_backup_plan.hpp"
#include "domain/unread_cues.hpp"
#include "domain/metadata_restore.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"

#include "read_stops.hpp"
#include "scratch_path.hpp"

using seabass::application::CancellationToken;
using seabass::application::NullProgressReporter;
using seabass::domain::CatalogRowRef;
using seabass::domain::CuePoint;
using seabass::domain::PlaylistMembership;
using seabass::domain::Track;
using seabass::infrastructure::local::MetadataSource;
using seabass::infrastructure::local::MetadataStore;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

fs::path scratchRoot()
{
    // seabass::testing::scratchRoot() (scratch_path.hpp) already
    // namespaces by pid -- ::getpid() doesn't exist in that unqualified
    // form on Windows, and appending it again here was redundant even on
    // platforms where it does.
    return seabass::testing::scratchRoot() / "seabass-metadata-store-test";
}

// Open file descriptors, where the platform lists them (-1 elsewhere):
// how a connection left open by a constructor that threw is seen.
long openDescriptors()
{
#if defined(__linux__)
    return static_cast<long>(std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator()));
#else
    return -1;
#endif
}

// Raw SQL on a closed store file: how a store written by an older build
// is made, and how what the open did to it is read back.
void rawExec(const fs::path &db, const std::string &sql)
{
    sqlite3 *raw = nullptr;
    assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
    const int rc = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    assert(rc == SQLITE_OK);
}

std::string rawText(const fs::path &db, const std::string &sql)
{
    sqlite3 *raw = nullptr;
    assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(raw, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
    std::string text = "<no row>";
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *value = sqlite3_column_text(stmt, 0);
        text = value ? reinterpret_cast<const char *>(value) : "<null>";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(raw);
    return text;
}

void writeFile(const fs::path &path, const std::string &data)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << data;
}

CuePoint memoryCue(double positionMs)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = positionMs;
    return cue;
}

CuePoint hotCue(int number, double positionMs, const std::string &color = "#FF0000")
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = number;
    cue.positionMs = positionMs;
    cue.color = color;
    return cue;
}

Track sampleTrack(const fs::path &stickRoot, const std::string &relative, const std::string &title)
{
    Track track;
    track.format = "rekordbox";
    track.sourceId = title;
    track.filePath = pathToUtf8(stickRoot / pathFromUtf8(relative));
    track.filename = pathToUtf8(pathFromUtf8(relative).filename());
    track.title = title;
    track.artist = "Kalte Nacht";
    track.durationSeconds = 361.5;
    track.bpm = 128.0;
    track.key = "Am";
    return track;
}

// Three catalog dates, and they are the only dates the merge rule ever
// compares. A stored row is dated with the catalog mtime of the stick
// its value came from, not with the clock, so both sides of every
// comparison below are one of these. The wall clock does not
// enter into it, which is what makes these cases deterministic. None is
// a 1 January or still to come: those count as not known (#658).
constexpr std::int64_t CatalogOld = 1'700'000'000;  // 2023
constexpr std::int64_t CatalogMid = 1'750'000'000;  // 2025
constexpr std::int64_t CatalogNew = 1'775'000'000;     // March 2026
constexpr std::int64_t CatalogNewest = 1'790'000'000;  // September 2026

MetadataSource sourceFor(const fs::path &stickRoot, const std::string &label = "RV2",
                          std::int64_t catalogModifiedAt = CatalogMid)
{
    MetadataSource source;
    source.stickRoot = stickRoot;
    source.libraryId = "library-abc";
    source.stickLabel = label;
    source.catalogModifiedAt = catalogModifiedAt;
    return source;
}

// MetadataBackupSummary's own comment says the counts "add up", and
// every case here asserts one of them at a time. That is the shape that
// let fillMissingDurations() lose a row per file while four counters
// looked right: a track that falls into none of the buckets is a track
// the store silently did not take, and this is the one place that holds
// cues no stick has any more.
//
// Checked on every call rather than per case, so no case can forget.
// tracksSeen is the input; the five buckets below are mutually
// exclusive by construction (added on !exists, the other three inside
// the matching if (exists), withoutIdentity before either), and this is
// what says so out loud.
void everyTrackCountedOnce(const seabass::infrastructure::local::MetadataBackupSummary &summary,
                           std::size_t handedIn)
{
    if (summary.cancelled) {
        // A cancelled run stops between tracks, so it reports on the
        // ones it reached and no more.
        assert(summary.tracksSeen <= static_cast<int>(handedIn));
        return;
    }
    assert(summary.tracksSeen == static_cast<int>(handedIn) && "every track handed in is a track seen");
    const int bucketed = summary.tracksAdded + summary.tracksUpdated + summary.tracksSkipped
        + summary.tracksUnchanged + summary.tracksWithoutIdentity + static_cast<int>(summary.leftAlone.size());
    if (bucketed != summary.tracksSeen) {
        std::cerr << "the buckets do not add up: " << summary.tracksSeen << " seen, " << bucketed
                  << " counted (added " << summary.tracksAdded << ", updated " << summary.tracksUpdated
                  << ", skipped " << summary.tracksSkipped << ", unchanged " << summary.tracksUnchanged
                  << ", without identity " << summary.tracksWithoutIdentity << ")\n";
    }
    assert(bucketed == summary.tracksSeen && "every track seen lands in exactly one bucket");
}

seabass::infrastructure::local::MetadataBackupSummary store(MetadataStore &store,
                                                             const std::vector<Track> &tracks,
                                                             const MetadataSource &source)
{
    const auto summary = store.store(tracks, source, NullProgressReporter::instance(), CancellationToken::none());
    everyTrackCountedOnce(summary, tracks.size());
    return summary;
}

}  // namespace

int main()
{
    const fs::path root = scratchRoot();
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path db = root / "local" / "metadata.db";

    // Two tracks that share one cover image, so the content-addressed
    // artwork store has something to collapse.
    const fs::path cover = stick / "PIONEER" / "Artwork" / "cover.jpg";
    writeFile(cover, "JPEGDATA-one-cover-for-two-tracks");
    writeFile(stick / "Contents" / "Kalte Nacht" / "Erste.mp3", "audio");
    writeFile(stick / "Contents" / "Kalte Nacht" / "Zweite.mp3", "audio");

    // ---- case 1: a first backup ------------------------------------
    {
        MetadataStore metadata(db);

        Track first = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        first.cues = {memoryCue(12'000.0), hotCue(1, 32000.0)};
        first.rating = 4;
        first.comment = "opener";
        first.artworkPath = pathToUtf8(cover);
        first.playlists = {PlaylistMembership{"Techno/Peak Time", 3}};

        Track second = sampleTrack(stick, "Contents/Kalte Nacht/Zweite.mp3", "Zweite");
        second.artworkPath = pathToUtf8(cover);

        const auto summary = store(metadata, {first, second}, sourceFor(stick));
        assert(summary.tracksSeen == 2);
        assert(summary.tracksAdded == 2);
        assert(summary.tracksUpdated == 0);
        assert(summary.cuesStored == 2);
        // One image on disk for two tracks: the second track's cover
        // hashes to a file that is already there.
        assert(summary.artworkFilesAdded == 1);
        assert(metadata.trackCount() == 2);

        const auto rows = metadata.browse("", 50, 0);
        assert(rows.size() == 2);
        // Ordered by artist then title, so "Erste" leads "Zweite".
        assert(rows[0].title == "Erste");
        assert(rows[0].cueCount == 2);
        assert(rows[0].playlistCount == 1);
        assert(rows[0].rating.has_value() && *rows[0].rating == 4);
        assert(rows[0].stickLabel == "RV2");
        assert(!rows[0].artworkPath.empty() && fs::exists(rows[0].artworkPath));
        assert(rows[1].title == "Zweite");
        assert(rows[1].cueCount == 0);
        assert(!rows[1].rating.has_value());
        // Both tracks point at the same image file.
        assert(rows[0].artworkPath == rows[1].artworkPath);
        // Where each row was last seen, with the stick's identity beside
        // its label: what Restore Metadata's stick picker keys on.
        const auto sources = metadata.stickSourcesByTrackId();
        assert(sources.size() == 2);
        for (const auto &[id, source] : sources) {
            assert(source.libraryId == "library-abc" && source.stickLabel == "RV2");
        }
        std::cout << "case 1 (first backup, cover art shared) OK\n";

        // readAll() has to hand the cover over too, not just browse().
        // It is the only side that knows where the copy landed, and a
        // restore proposal has no other way to draw one: the stick this
        // page exists for is the stick that lost its artwork. It used to
        // select every other field and leave this one empty, so every
        // proposal rendered a blank tile.
        const auto all = metadata.readAll();
        assert(all.size() == 2);
        for (const auto &track : all) {
            assert(!track.artworkPath.empty());
            assert(fs::exists(pathFromUtf8(track.artworkPath)));
            assert(track.artworkPath == rows[0].artworkPath);
        }
        std::cout << "case 1b (readAll hands over the cover it copied) OK\n";
    }

    // ---- case 2: the same stick again, nothing new ------------------
    {
        MetadataStore metadata(db);
        Track first = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        first.cues = {memoryCue(12'000.0), hotCue(1, 32000.0)};
        first.rating = 4;
        first.comment = "opener";
        first.artworkPath = pathToUtf8(cover);

        const auto summary = store(metadata, {first}, sourceFor(stick));
        assert(summary.tracksAdded == 0);
        // Nothing was written, because nothing differed. Under the old
        // per-run policy an "overwrite" run rewrote every field it was
        // given whether or not it differed, which meant deleting and
        // re-inserting every cue of every track on every run. The merge
        // rule's first question is whether the two copies disagree at
        // all, and a run over an unchanged stick now answers no.
        assert(summary.tracksUpdated == 0);
        assert(summary.tracksUnchanged == 1);
        assert(summary.tracksSkipped == 0);
        assert(summary.cuesStored == 0);
        // The image was already stored, so nothing is hashed or copied
        // again -- a second run over an unchanged stick must not cost
        // what the first did.
        assert(summary.artworkFilesAdded == 0);
        assert(metadata.trackCount() == 2);
        // And the cues it did not rewrite are still there.
        assert(metadata.browse("Erste", 10, 0)[0].cueCount == 2);
        std::cout << "case 2 (an unchanged stick is read and nothing is rewritten) OK\n";
    }

    // ---- case 3: a disagreement the stored copy wins ----------------
    //
    // Same number of cues on each side, in different places, and a stick
    // whose catalogs have not been written since the entry was stored.
    // Nothing separates the two sets but their dates, so what is stored
    // stays. The empty incoming comment erases nothing either way.
    {
        MetadataStore metadata(db);
        Track changed = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        changed.cues = {memoryCue(12'000.0), hotCue(1, 48000.0)};  // hot cue moved
        changed.rating = 2;
        changed.comment = "";  // nothing incoming: never a conflict

        const auto kept = store(metadata, {changed}, sourceFor(stick, "RV2", CatalogOld));
        assert(kept.tracksSkipped == 1);
        assert(kept.tracksUpdated == 0);
        auto rows = metadata.browse("Erste", 10, 0);
        assert(rows.size() == 1);
        assert(*rows[0].rating == 4);
        assert(rows[0].comment == "opener");  // untouched, not blanked
        auto cues = metadata.cuesFor(rows[0].id);
        assert(cues.size() == 2);
        assert(cues[1].positionMs == 32000.0);

        // ---- case 3b: the same disagreement, a stick worked on since
        //
        // The only thing that changed is which side was written last,
        // and that is enough to reverse every decision above.
        const auto taken = store(metadata, {changed}, sourceFor(stick, "RV2", CatalogNew));
        assert(taken.tracksUpdated == 1);
        assert(taken.tracksSkipped == 0);
        rows = metadata.browse("Erste", 10, 0);
        assert(*rows[0].rating == 2);
        assert(rows[0].comment == "opener");  // an empty incoming value erases nothing
        cues = metadata.cuesFor(rows[0].id);
        assert(cues.size() == 2);
        assert(cues[1].positionMs == 48000.0);
        std::cout << "case 3 (the later edit wins when nothing else separates them) OK\n";
    }

    // ---- case 3c: more cues beats a more recent edit -----------------
    //
    // The case the rule exists for. A re-export leaves one cue where
    // three used to be, and the catalog it leaves behind is brand new.
    // The larger stored set survives anyway.
    {
        const fs::path cueCountDb = root / "cue-counts" / "metadata.db";
        MetadataStore metadata(cueCountDb);
        Track full = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        full.cues = {memoryCue(12'000.0), hotCue(1, 32000.0), hotCue(2, 64000.0)};
        store(metadata, {full}, sourceFor(stick, "RV2", CatalogOld));

        Track reExported = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        reExported.cues = {memoryCue(12'000.0)};
        const auto summary = store(metadata, {reExported}, sourceFor(stick, "RV2", CatalogNew));
        assert(summary.tracksSkipped == 1);
        assert(summary.tracksUpdated == 0);
        const auto rows = metadata.browse("Erste", 10, 0);
        assert(rows[0].cueCount == 3);

        // And the other direction: a stick that has gained cues gives
        // them to a store that has fewer, however old the catalog is.
        Track recued = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        recued.cues = {memoryCue(12'000.0), hotCue(1, 32000.0), hotCue(2, 64000.0), hotCue(3, 96000.0)};
        const auto grew = store(metadata, {recued}, sourceFor(stick, "RV2", CatalogOld));
        assert(grew.tracksUpdated == 1);
        assert(metadata.browse("Erste", 10, 0)[0].cueCount == 4);
        std::cout << "case 3c (more cues wins, whichever side was written last) OK\n";
    }

    // ---- case 3d: a loop is never the cue at its start ----------------
    //
    // The stick made pad 1 a loop since the backup. Compared as one cue,
    // the newer loop was "unchanged" and never stored; the store kept the
    // cue. Compared as Sync compares now, and its out point counts too.
    // And within half a beat when the stick and the store agree on a
    // tempo, the 60 ms fallback otherwise.
    {
        const fs::path loopDb = root / "loops" / "metadata.db";
        MetadataStore metadata(loopDb);
        Track before = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        before.bpm = 128.0;
        before.cues = {memoryCue(12'000.0), hotCue(1, 32000.0)};
        store(metadata, {before}, sourceFor(stick, "RV2", CatalogOld));

        Track looped = before;
        CuePoint loop = hotCue(1, 32000.0);
        loop.isLoop = true;
        loop.loopEndMs = 36000.0;
        looped.cues = {memoryCue(12'000.0), loop};
        const auto taken = store(metadata, {looped}, sourceFor(stick, "RV2", CatalogNew));
        assert(taken.tracksUpdated == 1 && "the loop is a change, not the stored cue");
        auto cues = metadata.cuesFor(metadata.browse("Erste", 10, 0)[0].id);
        assert(cues.size() == 2 && (cues[0].isLoop || cues[1].isLoop));

        Track longer = looped;
        longer.cues[1].loopEndMs = 40000.0;
        // Edited after the loop was stored: the later edit wins a tie.
        assert(store(metadata, {longer}, sourceFor(stick, "RV2", CatalogNew + 3700)).tracksUpdated == 1
               && "a loop whose out point moved is another loop");

        Track drifted = longer;
        drifted.cues[0].positionMs = 12'100.0;
        assert(store(metadata, {drifted}, sourceFor(stick, "RV2", CatalogNew + 7200)).tracksUnchanged == 1
               && "100 ms is within half a beat at 128 BPM");
        std::cout << "case 3d (a loop is never the cue at its start; half a beat with a tempo) OK\n";
    }

    // ---- case 4: filling a blank is not a conflict ------------------
    {
        MetadataStore metadata(db);
        Track second = sampleTrack(stick, "Contents/Kalte Nacht/Zweite.mp3", "Zweite");
        second.cues = {memoryCue(1000.0)};
        second.rating = 5;

        // A stick older than the stored row, so every dated decision
        // would go the other way. The stored row has neither cues nor a
        // rating, so there is nothing to keep and both land regardless.
        const auto summary = store(metadata, {second}, sourceFor(stick, "RV2", CatalogOld));
        assert(summary.tracksUpdated == 1);
        assert(summary.tracksSkipped == 0);
        const auto rows = metadata.browse("Zweite", 10, 0);
        assert(rows[0].cueCount == 1);
        assert(*rows[0].rating == 5);
        std::cout << "case 4 (a blank is filled however old the stick is) OK\n";
    }

    // ---- case 5: the same track, a different stick ------------------
    //
    // The whole point of the feature: the same recording on a rebuilt
    // stick, under a different path, mounted somewhere else. It is
    // matched on artist, title and length, so it lands on the row it
    // already had rather than adding a second one. A path-keyed store
    // would have made two.
    {
        const fs::path otherStick = root / "another-mount" / "REBUILT";
        writeFile(otherStick / "Music" / "2026" / "erste-remaster.mp3", "audio");
        MetadataStore metadata(db);
        Track moved = sampleTrack(otherStick, "Music/2026/erste-remaster.mp3", "Erste");
        moved.rating = 3;

        // Dated later than anything stored so far, so the rating it
        // brings actually lands. What this case is about is the row it
        // lands ON: one, not a second one filed under the new path.
        const auto summary = store(metadata, {moved}, sourceFor(otherStick, "REBUILT", CatalogNewest));
        assert(summary.tracksAdded == 0);
        assert(summary.tracksUpdated == 1);
        assert(metadata.trackCount() == 2);  // still two rows, not three
        const auto rows = metadata.browse("Erste", 10, 0);
        assert(rows[0].stickLabel == "REBUILT");
        assert(rows[0].relativePath == "Music/2026/erste-remaster.mp3");
        // The cues from the first stick are still there: this stick had
        // none to overwrite them with.
        assert(rows[0].cueCount == 2);
        std::cout << "case 5 (the same recording under another path is one row) OK\n";
    }

    // ---- case 5b: same artist and title, different length ------------
    //
    // A radio edit and an extended mix. Length is the guard that keeps
    // them apart; without it one would silently take the other's cues.
    {
        const fs::path mixDb = root / "mixes" / "metadata.db";
        MetadataStore metadata(mixDb);
        Track radioEdit = sampleTrack(stick, "Contents/A/edit.mp3", "One Track");
        radioEdit.durationSeconds = 210.0;
        radioEdit.cues = {hotCue(1, 1000.0)};
        Track extended = sampleTrack(stick, "Contents/A/extended.mp3", "One Track");
        extended.durationSeconds = 480.0;
        extended.cues = {hotCue(1, 9000.0)};

        store(metadata, {radioEdit, extended}, sourceFor(stick));
        assert(metadata.trackCount() == 2);

        // And a re-read of the shorter one, two seconds out, still finds
        // its own row rather than making a third.
        Track reread = radioEdit;
        reread.durationSeconds = 211.5;
        const auto again = store(metadata, {reread}, sourceFor(stick));
        assert(again.tracksAdded == 0);
        assert(metadata.trackCount() == 2);
        std::cout << "case 5b (same title, different length, two tracks) OK\n";
    }

    // ---- case 5c: a "|" in a title or artist, two tracks (#329) -------
    //
    // Title "A|B" by "C" and title "A" by "B|C" used to pack into one
    // match key, so the second track took the first's row for itself and
    // overwrote its cues.
    {
        const fs::path pipeDb = root / "pipes" / "metadata.db";
        MetadataStore metadata(pipeDb);
        Track pipeInTitle = sampleTrack(stick, "Contents/A/pipe-title.mp3", "A|B");
        pipeInTitle.artist = "C";
        pipeInTitle.cues = {hotCue(1, 1000.0)};
        Track pipeInArtist = sampleTrack(stick, "Contents/A/pipe-artist.mp3", "A");
        pipeInArtist.artist = "B|C";
        pipeInArtist.cues = {hotCue(2, 2000.0, "#00FF00")};

        store(metadata, {pipeInTitle, pipeInArtist}, sourceFor(stick));
        assert(metadata.trackCount() == 2 && "two rows, not one row overwritten");

        // A re-read of both finds each its own row, cues intact.
        const auto again = store(metadata, {pipeInTitle, pipeInArtist}, sourceFor(stick, "RV2", CatalogNew));
        assert(again.tracksAdded == 0 && "neither re-read adds a row");
        assert(metadata.trackCount() == 2);
        for (const Track &t : metadata.readAll()) {
            if (t.title == "A|B") {
                assert(t.cues.size() == 1 && t.cues[0].positionMs == 1000.0 && "its cues were not overwritten");
            } else {
                assert(t.title == "A" && t.artist == "B|C");
                assert(t.cues.size() == 1 && t.cues[0].positionMs == 2000.0);
            }
        }
        std::cout << "case 5c (a '|' in a title or artist does not collide the match key, #329) OK\n";
    }

    // ---- case 5d: a row keyed before the separator changed (#329) -----
    //
    // The match key a past build stored packed title + "|" + artist.
    // The first open moves such a key to the new packing, so the next
    // backup finds that row instead of adding a second one. Stored again
    // under another path and filename, so only the match key can find it
    // (the "fn:" fallback names no row).
    {
        const fs::path oldKeyDb = root / "oldkey" / "metadata.db";
        Track song = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        song.cues = {hotCue(1, 32000.0)};
        {
            MetadataStore metadata(oldKeyDb);
            store(metadata, {song}, sourceFor(stick));
            assert(metadata.trackCount() == 1);
        }
        // The store as an older build left it: "ta:" + normalizeFilename(
        // title + "|" + artist), and no record of the key's format.
        rawExec(oldKeyDb, "UPDATE tracks SET match_key = 'ta:erste|kaltenacht';"
                          "DROP TABLE IF EXISTS title_artist_key_version;");
        {
            MetadataStore reopened(oldKeyDb);
            Track moved = sampleTrack(stick, "Contents/Kalte Nacht/Erste (1).mp3", "Erste");
            moved.cues = {hotCue(1, 32000.0)};
            const auto summary = store(reopened, {moved}, sourceFor(stick, "RV2", CatalogNew));
            assert(summary.tracksAdded == 0 && "the migrated row is found by its key, not duplicated");
            assert(reopened.trackCount() == 1);
        }
        std::cout << "case 5d (a store's old '|' match keys are moved on open, #329) OK\n";
    }

    // ---- case 5e: a match key built from other values (#329) ----------
    //
    // A row's title can change while its match key stays (an update that
    // brings no artist keeps the key). Such a key is not the old packing
    // of the row's own title and artist, so the open leaves it alone, and
    // the row is still found the way it was before, by its filename.
    {
        const fs::path otherKeyDb = root / "otherkey" / "metadata.db";
        Track song = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        song.cues = {hotCue(1, 32000.0)};
        {
            MetadataStore metadata(otherKeyDb);
            store(metadata, {song}, sourceFor(stick));
        }
        rawExec(otherKeyDb, "UPDATE tracks SET title = 'Erste (Edit)', match_key = 'ta:erste|kaltenacht';"
                            "DROP TABLE IF EXISTS title_artist_key_version;");
        {
            MetadataStore reopened(otherKeyDb);
            assert(rawText(otherKeyDb, "SELECT match_key FROM tracks") == "ta:erste|kaltenacht"
                   && "a key not built from the row's own fields is not rekeyed");
            const auto summary = store(reopened, {song}, sourceFor(stick, "RV2", CatalogNew));
            assert(summary.tracksAdded == 0 && "the row is still found by its filename");
            assert(reopened.trackCount() == 1);
        }
        std::cout << "case 5e (a match key built from other values is left alone, #329) OK\n";
    }

    // ---- case 5f: the move is not a one-time step (#329) --------------
    //
    // Stable 1.0.x rewrites a key back to the "|" form on its backups, so
    // an old-form row written after the first open is moved by the next.
    {
        const fs::path onceDb = root / "oncekey" / "metadata.db";
        Track song = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        {
            MetadataStore metadata(onceDb);
            store(metadata, {song}, sourceFor(stick));
        }
        rawExec(onceDb, "UPDATE tracks SET match_key = 'ta:erste|kaltenacht';");
        {
            MetadataStore again(onceDb);
        }
        assert(rawText(onceDb, "SELECT match_key FROM tracks") != "ta:erste|kaltenacht"
               && "the next open moved the old-form key");
        std::cout << "case 5f (an old-form key written after an open is moved at the next, #329) OK\n";
    }

    // ---- case 5g: nothing to move, no write lock (#329) ---------------
    {
        const fs::path freeDb = root / "nolock" / "metadata.db";
        Track song = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        {
            MetadataStore metadata(freeDb);
            store(metadata, {song}, sourceFor(stick));
        }
        sqlite3 *holder = nullptr;
        assert(sqlite3_open(pathToUtf8(freeDb).c_str(), &holder) == SQLITE_OK);
        assert(sqlite3_exec(holder, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
        const auto began = std::chrono::steady_clock::now();
        {
            MetadataStore again(freeDb);
            assert(again.trackCount() == 1);
        }
        assert(std::chrono::steady_clock::now() - began < std::chrono::seconds(2)
               && "nothing to move: the open did not wait for the write lock");
        sqlite3_exec(holder, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(holder);
        std::cout << "case 5g (an open with nothing to move takes no write lock, #329) OK\n";
    }

    // ---- case 5h: a move that cannot be made (#329) -------------------
    //
    // A writer holding the lock past the busy timeout: the store still
    // opens, the keys stay, and the row is found by its filename.
    {
        const fs::path busyDb = root / "busykey" / "metadata.db";
        Track song = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        {
            MetadataStore metadata(busyDb);
            store(metadata, {song}, sourceFor(stick));
        }
        rawExec(busyDb, "UPDATE tracks SET match_key = 'ta:erste|kaltenacht';");
        sqlite3 *holder = nullptr;
        assert(sqlite3_open(pathToUtf8(busyDb).c_str(), &holder) == SQLITE_OK);
        assert(sqlite3_exec(holder, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
        {
            MetadataStore opened(busyDb);
            assert(opened.trackCount() == 1 && "the store opened and reads its row");
            sqlite3_exec(holder, "ROLLBACK", nullptr, nullptr, nullptr);
            assert(rawText(busyDb, "SELECT match_key FROM tracks") == "ta:erste|kaltenacht");
            const auto summary = store(opened, {song}, sourceFor(stick, "RV2", CatalogNew));
            assert(summary.tracksAdded == 0 && "the row is found by its filename");
            assert(opened.trackCount() == 1);
        }
        sqlite3_close(holder);
        std::cout << "case 5h (a move that cannot be made leaves the store open, #329) OK\n";
    }

    // ---- case 6: rows with no file on this stick --------------------
    {
        MetadataStore metadata(db);
        Track streaming = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        streaming.streamingSource = "TIDAL";
        Track unresolved;
        unresolved.format = "engine";
        unresolved.title = "Nowhere";

        const auto summary = store(metadata, {streaming, unresolved}, sourceFor(stick));
        assert(summary.tracksSeen == 2);
        assert(summary.tracksWithoutIdentity == 2);
        assert(summary.tracksAdded == 0);
        assert(metadata.trackCount() == 2);
        std::cout << "case 6 (streaming links and rows with nothing to match on) OK\n";
    }

    // ---- case 7: unrated is not zero -------------------------------
    {
        const fs::path ratingDb = root / "ratings" / "metadata.db";
        MetadataStore metadata(ratingDb);
        Track zero = sampleTrack(stick, "Contents/A/zero.mp3", "Zero");
        zero.rating = 0;
        Track none = sampleTrack(stick, "Contents/A/none.mp3", "None");

        store(metadata, {zero, none}, sourceFor(stick));
        const auto rows = metadata.browse("", 10, 0);
        assert(rows.size() == 2);
        // Ordered by title within the one artist.
        assert(rows[0].title == "None" && !rows[0].rating.has_value());
        assert(rows[1].title == "Zero" && rows[1].rating.has_value() && *rows[1].rating == 0);
        std::cout << "case 7 (explicitly 0 stars survives as 0, unrated as absent) OK\n";
    }

    // ---- case 8: browse search and paging ---------------------------
    {
        MetadataStore metadata(db);
        assert(metadata.trackCount("erste") == 1);   // case-insensitive
        assert(metadata.trackCount("kalte") == 2);   // the artist matches too, not only the title
        assert(metadata.trackCount("zzz") == 0);
        assert(metadata.browse("", 1, 0).size() == 1);
        assert(metadata.browse("", 1, 1).size() == 1);
        assert(metadata.browse("", 1, 0)[0].id != metadata.browse("", 1, 1)[0].id);
        std::cout << "case 8 (search and paging) OK\n";
    }

    // ---- case 9: readAll carries cues, for matching -----------------
    {
        MetadataStore metadata(db);
        const auto tracks = metadata.readAll();
        assert(tracks.size() == 2);
        bool foundCues = false;
        for (const auto &track : tracks) {
            assert(track.format == "metadata-store");
            // No path at all, deliberately. matchTracks() treats an
            // exact path match as decisive and needs no other evidence,
            // which is right when both sides read one stick and wrong
            // for a store that outlives it. Empty is what guarantees
            // the store is always matched on title, artist and length.
            assert(track.filePath.empty());
            // And a date, so the merge rule has something to compare
            // against a stick's catalog mtime.
            assert(track.metadataModifiedAt > 0);
            if (track.title == "Erste") {
                assert(track.cues.size() == 2);
                foundCues = true;
            }
        }
        assert(foundCues);
        std::cout << "case 9 (readAll is a LibraryReader over the store) OK\n";
    }

    // ---- case 10: cancellation keeps what it wrote ------------------
    {
        const fs::path cancelDb = root / "cancel" / "metadata.db";
        MetadataStore metadata(cancelDb);
        CancellationToken token;
        token.cancel();
        Track track = sampleTrack(stick, "Contents/A/one.mp3", "One");
        const auto summary = metadata.store({track}, sourceFor(stick), NullProgressReporter::instance(), token);
        // The branch of the invariant that only a cancelled run reaches,
        // and the run most likely to leave the buckets disagreeing with
        // tracksSeen, since it stops between tracks. Called here because
        // this case goes straight to store() rather than through the
        // helper the other cases use.
        everyTrackCountedOnce(summary, 1);
        assert(summary.cancelled);
        assert(summary.tracksSeen == 0);
        assert(metadata.trackCount() == 0);
        std::cout << "case 10 (a cancelled run commits what it had) OK\n";
    }

    // ---- case 11: a database from another schema ---------------------
    //
    // Pre-1.0, the schema changes and there is no migration. What must
    // never happen is losing the file: this store may hold the only copy
    // of cues a reformatted stick no longer has.
    {
        const fs::path oldDb = root / "old-schema" / "metadata.db";
        fs::create_directories(oldDb.parent_path());
        {
            // A plausible earlier schema: a tracks table keyed the way
            // this store used to key it, and a version that is not ours.
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            sqlite3_exec(raw, "CREATE TABLE tracks (id INTEGER PRIMARY KEY, path_key TEXT)", nullptr, nullptr,
                         nullptr);
            sqlite3_exec(raw, "INSERT INTO tracks (path_key) VALUES ('contents/a.mp3')", nullptr, nullptr, nullptr);
            sqlite3_exec(raw, "CREATE TABLE schema_version (version INTEGER NOT NULL)", nullptr, nullptr, nullptr);
            sqlite3_exec(raw, "INSERT INTO schema_version (version) VALUES (99)", nullptr, nullptr, nullptr);
            sqlite3_close(raw);
        }

        MetadataStore metadata(oldDb);
        // A working store, not a thrown error and not a broken one.
        Track track = sampleTrack(stick, "Contents/A/new.mp3", "New");
        track.cues = {memoryCue(12'000.0)};
        const auto summary = store(metadata, {track}, sourceFor(stick));
        assert(summary.tracksAdded == 1);
        assert(metadata.trackCount() == 1);

        // And the old file is still on disk, beside it.
        bool foundSuperseded = false;
        for (const auto &entry : fs::directory_iterator(oldDb.parent_path())) {
            if (pathToUtf8(entry.path().filename()).find("metadata.db.superseded-99-") == 0) {
                foundSuperseded = true;
            }
        }
        assert(foundSuperseded);
        std::cout << "case 11 (a database from another schema is moved aside, never deleted) OK\n";
    }

    // ---- case 12: either key finds the row ---------------------------
    //
    // A track first catalogued with no artist is filed under its
    // filename. When the DJ fixes the tags, the next backup must land on
    // the row it already has -- the one holding the cues -- rather than
    // start a second one under the new spelling.
    {
        const fs::path keyDb = root / "keys" / "metadata.db";
        MetadataStore metadata(keyDb);

        Track untagged = sampleTrack(stick, "Contents/A/mystery.mp3", "");
        untagged.title.clear();
        untagged.artist.clear();
        untagged.cues = {hotCue(1, 5000.0), hotCue(2, 9000.0)};
        store(metadata, {untagged}, sourceFor(stick, "RV2", CatalogOld));
        assert(metadata.trackCount() == 1);
        assert(metadata.browse("", 10, 0)[0].cueCount == 2);

        Track tagged = sampleTrack(stick, "Contents/A/mystery.mp3", "Mystery");
        tagged.rating = 5;
        const auto summary = store(metadata, {tagged}, sourceFor(stick, "RV2", CatalogNew));
        assert(summary.tracksAdded == 0);
        assert(summary.tracksUpdated == 1);
        assert(metadata.trackCount() == 1);  // one track, not two
        auto rows = metadata.browse("", 10, 0);
        assert(rows[0].title == "Mystery");
        assert(rows[0].cueCount == 2);  // the cues it was stored with
        assert(*rows[0].rating == 5);

        // And back the other way: a catalog that has since lost the tags
        // still finds the row, and does not strip the strong key off it.
        Track lostTagsAgain = sampleTrack(stick, "Contents/A/mystery.mp3", "");
        lostTagsAgain.title.clear();
        lostTagsAgain.artist.clear();
        const auto again = store(metadata, {lostTagsAgain}, sourceFor(stick, "RV2", CatalogOld));
        assert(again.tracksAdded == 0);
        assert(metadata.trackCount() == 1);
        rows = metadata.browse("", 10, 0);
        // The title the row already had survives a reading that has none.
        assert(rows[0].title == "Mystery");
        std::cout << "case 12 (one row, found by title or by filename) OK\n";
    }

    // ---- case 13: version 1 is migrated, not moved aside -------------
    //
    // The exception to case 11, and the reason for it: a version-1 store
    // may hold the only copy of cues a reformatted stick no longer has,
    // and moving it aside would be a correct decision that still lost
    // them. One added column is worth migrating in place.
    {
        const fs::path oldDb = root / "schema-one" / "metadata.db";
        fs::create_directories(oldDb.parent_path());
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            // Version 1's tracks table, with the one key column it had.
            sqlite3_exec(raw,
                         "CREATE TABLE tracks (id INTEGER PRIMARY KEY, match_key TEXT NOT NULL, "
                         "relative_path TEXT NOT NULL, filename TEXT NOT NULL, "
                         "title TEXT NOT NULL DEFAULT '', artist TEXT NOT NULL DEFAULT '', "
                         "duration_seconds REAL NOT NULL DEFAULT 0, bpm REAL NOT NULL DEFAULT 0, "
                         "music_key TEXT NOT NULL DEFAULT '', rating INTEGER, "
                         "comment TEXT NOT NULL DEFAULT '', play_count INTEGER, "
                         "last_played_at TEXT NOT NULL DEFAULT '', artwork_sha TEXT NOT NULL DEFAULT '', "
                         "artwork_extension TEXT NOT NULL DEFAULT '', library_id TEXT NOT NULL DEFAULT '', "
                         "stick_label TEXT NOT NULL DEFAULT '', source_format TEXT NOT NULL DEFAULT '', "
                         "first_seen TEXT NOT NULL, updated_at TEXT NOT NULL)",
                         nullptr, nullptr, nullptr);
            sqlite3_exec(raw,
                         "CREATE TABLE cues (track_id INTEGER NOT NULL, kind TEXT NOT NULL, "
                         "hot_number INTEGER NOT NULL DEFAULT 0, position_ms REAL NOT NULL DEFAULT 0, "
                         "color TEXT NOT NULL DEFAULT '', comment TEXT NOT NULL DEFAULT '', "
                         "is_loop INTEGER NOT NULL DEFAULT 0, loop_end_ms REAL NOT NULL DEFAULT 0)",
                         nullptr, nullptr, nullptr);
            // One row keyed by title and artist, one keyed by filename.
            sqlite3_exec(raw,
                         "INSERT INTO tracks (match_key, relative_path, filename, title, artist, "
                         "duration_seconds, first_seen, updated_at) VALUES "
                         "('ta:kept|kaltenacht', 'Contents/A/kept.mp3', 'kept.mp3', 'Kept', 'Kalte Nacht', "
                         "361.5, '2026-01-01T00:00:00Z', '2026-01-01T00:00:00Z')",
                         nullptr, nullptr, nullptr);
            sqlite3_exec(raw,
                         "INSERT INTO tracks (match_key, relative_path, filename, title, artist, "
                         "duration_seconds, first_seen, updated_at) VALUES "
                         "('fn:weak.mp3', 'Contents/A/weak.mp3', 'weak.mp3', '', '', "
                         "361.5, '2026-01-01T00:00:00Z', '2026-01-01T00:00:00Z')",
                         nullptr, nullptr, nullptr);
            sqlite3_exec(raw, "INSERT INTO cues (track_id, kind, position_ms) VALUES (1, 'memory', 4000)", nullptr,
                         nullptr, nullptr);
            sqlite3_exec(raw, "CREATE TABLE playlists (track_id INTEGER NOT NULL, name TEXT NOT NULL, "
                              "position INTEGER NOT NULL DEFAULT -1)",
                         nullptr, nullptr, nullptr);
            sqlite3_exec(raw, "CREATE TABLE schema_version (version INTEGER NOT NULL)", nullptr, nullptr, nullptr);
            sqlite3_exec(raw, "INSERT INTO schema_version (version) VALUES (1)", nullptr, nullptr, nullptr);
            sqlite3_close(raw);
        }

        MetadataStore metadata(oldDb);
        // Everything that was in there is still in there.
        assert(metadata.trackCount() == 2);
        const auto rows = metadata.browse("Kept", 10, 0);
        assert(rows.size() == 1);
        assert(rows[0].cueCount == 1);

        // Nothing was moved aside: the file itself was migrated.
        for (const auto &entry : fs::directory_iterator(oldDb.parent_path())) {
            assert(pathToUtf8(entry.path().filename()).find("superseded") == std::string::npos);
        }

        // And the weak row's key was carried into the new column, so the
        // strong key can now replace it without the row losing the only
        // way it could still be found.
        Track nowTagged = sampleTrack(stick, "Contents/A/weak.mp3", "Weak");
        const auto summary = store(metadata, {nowTagged}, sourceFor(stick, "RV2", CatalogNew));
        assert(summary.tracksAdded == 0);
        assert(metadata.trackCount() == 2);
        std::cout << "case 13 (a version-1 store is migrated in place, keeping its cues) OK\n";
    }

    // ---- case 14: deleting stored tracks ----------------------------
    {
        const fs::path deleteDb = root / "deletes" / "metadata.db";
        MetadataStore metadata(deleteDb);
        Track first = sampleTrack(stick, "Contents/A/one.mp3", "One");
        first.cues = {memoryCue(12'000.0), hotCue(1, 1000.0)};
        first.playlists = {PlaylistMembership{"Techno", 0}};
        Track second = sampleTrack(stick, "Contents/A/two.mp3", "Two");
        second.cues = {memoryCue(12'000.0)};
        store(metadata, {first, second}, sourceFor(stick));
        assert(metadata.trackCount() == 2);

        const auto rows = metadata.browse("One", 10, 0);
        assert(rows.size() == 1);
        const std::int64_t goneId = rows[0].id;
        assert(metadata.removeTracks({goneId}) == 1);
        assert(metadata.trackCount() == 1);
        // The cues and playlist rows went with it, rather than being
        // left owned by nothing.
        assert(metadata.cuesFor(goneId).empty());
        assert(metadata.playlistsFor(goneId).empty());
        // The track that was not asked for is untouched.
        assert(metadata.browse("Two", 10, 0).size() == 1);
        assert(metadata.browse("Two", 10, 0)[0].cueCount == 1);
        // A second delete of the same id removes nothing and says so.
        assert(metadata.removeTracks({goneId}) == 0);
        assert(metadata.removeTracks({}) == 0);
        std::cout << "case 14 (deleting a stored track takes its cues with it) OK\n";
    }

    // ---- case 15: a re-run does not re-date what it did not change ---
    //
    // From a review finding. authored_at used to be updated_at, which
    // every pass over a row bumped to the clock whether or not anything
    // was written. A routine backup of a stick you had not touched then
    // dated the store later than work done on another stick in between,
    // and the merge rule preferred the store to that work -- silently,
    // and in the direction that loses the newer cues.
    {
        const fs::path driftDb = root / "drift" / "metadata.db";
        MetadataStore metadata(driftDb);

        // Day 1: stick A, comment "from A".
        Track onA = sampleTrack(stick, "Contents/A/shared.mp3", "Shared");
        onA.comment = "from A";
        store(metadata, {onA}, sourceFor(stick, "A", CatalogOld));

        // Day 3: a routine re-run over A, which has not been touched.
        // Nothing is written, and nothing may be re-dated either.
        const auto rerun = store(metadata, {onA}, sourceFor(stick, "A", CatalogMid));
        assert(rerun.tracksUnchanged == 1);
        assert(rerun.tracksUpdated == 0);

        // Day 6: stick B, whose catalogs were written between the two
        // runs above, carrying a comment the DJ wrote there. It is newer
        // than the stored value's own date and must win -- which it only
        // does if the re-run left that date alone.
        Track onB = sampleTrack(stick, "Contents/A/shared.mp3", "Shared");
        onB.comment = "from B";
        const auto fromB = store(metadata, {onB}, sourceFor(stick, "B", CatalogMid));
        assert(fromB.tracksUpdated == 1);
        assert(metadata.browse("Shared", 10, 0)[0].comment == "from B");
        std::cout << "case 15 (a run that changes nothing re-dates nothing) OK\n";
    }

    // ---- case 16: a stored value keeps the date of the stick it came from
    //
    // The other half of the same finding. A value read off a stick is as
    // old as that stick's catalogs, not as young as the moment Seabass
    // happened to read it -- otherwise plugging in an old stick would
    // make its months-old cues beat a newer stick's simply by being read
    // second.
    {
        const fs::path provenanceDb = root / "provenance" / "metadata.db";
        MetadataStore metadata(provenanceDb);

        // An old stick, read today.
        Track old = sampleTrack(stick, "Contents/A/prov.mp3", "Prov");
        old.comment = "ancient";
        store(metadata, {old}, sourceFor(stick, "OLD", CatalogOld));

        // A stick whose catalogs are newer than that one's, but still
        // long in the past. It wins on its own date, not on when it was
        // read.
        Track newer = sampleTrack(stick, "Contents/A/prov.mp3", "Prov");
        newer.comment = "recent";
        const auto summary = store(metadata, {newer}, sourceFor(stick, "NEW", CatalogMid));
        assert(summary.tracksUpdated == 1);
        assert(metadata.browse("Prov", 10, 0)[0].comment == "recent");

        // And the reverse order gives the same answer, which is the
        // whole point: the outcome is a property of the two sticks, not
        // of which was plugged in last.
        const auto backwards = store(metadata, {old}, sourceFor(stick, "OLD", CatalogOld));
        assert(backwards.tracksSkipped == 1);
        assert(metadata.browse("Prov", 10, 0)[0].comment == "recent");
        std::cout << "case 16 (a stored value carries its source stick's date) OK\n";
    }

    // ---- case 17: a filename never adopts another track's row --------
    //
    // From a review finding, and the scenario is specific enough that a
    // looser one passes against the bug. Three things have to line up:
    // the incoming track's artist and title must name a stored row, that
    // row must be rejected on length, and a DIFFERENT row must share the
    // incoming filename and agree on length.
    //
    // That is a radio edit and an extended mix of one song, plus any
    // unrelated recording exported under the same basename -- "01.mp3",
    // "track01.mp3", "audio.mp3" -- which is ordinary on a stick built
    // by dragging folders around.
    //
    // The old lookup ORed both keys into one query. The radio edit was
    // rejected on length, the loop fell through to the unrelated row,
    // adopted it, and the UPDATE stamped it with the extended mix's
    // title and artist. Another track's cues, relabelled, with no error
    // anywhere. A strong-key hit has to be decisive even when it ends in
    // no match.
    {
        const fs::path collisionDb = root / "collision" / "metadata.db";
        MetadataStore metadata(collisionDb);

        // The radio edit: same artist and title as what arrives later,
        // three and a half minutes long, filed under mix.mp3.
        Track radioEdit = sampleTrack(stick, "Contents/A/mix.mp3", "One Track");
        radioEdit.durationSeconds = 210.0;
        radioEdit.cues = {hotCue(1, 1000.0)};

        // An unrelated recording that happens to share that basename,
        // and happens to be as long as the extended mix.
        Track unrelated = sampleTrack(stick, "Contents/B/mix.mp3", "Quite Other");
        unrelated.artist = "Someone Else";
        unrelated.durationSeconds = 480.0;
        unrelated.cues = {hotCue(1, 5000.0), hotCue(2, 9000.0)};
        unrelated.comment = "not to be touched";

        store(metadata, {radioEdit, unrelated}, sourceFor(stick, "RV2", CatalogOld));
        assert(metadata.trackCount() == 2);

        // The extended mix arrives: strong key names the radio edit,
        // which is rejected on length; filename names the unrelated row,
        // whose length agrees.
        Track extended = sampleTrack(stick, "Contents/A/mix.mp3", "One Track");
        extended.durationSeconds = 480.0;
        extended.cues = {hotCue(1, 400000.0)};

        const auto summary = store(metadata, {extended}, sourceFor(stick, "RV2", CatalogNew));
        assert(summary.tracksAdded == 1);    // a row of its own
        assert(summary.tracksUpdated == 0);  // nobody else's
        assert(metadata.trackCount() == 3);

        // The unrelated recording still says what it always said.
        const auto others = metadata.browse("Quite Other", 10, 0);
        assert(others.size() == 1);
        assert(others[0].artist == "Someone Else");
        assert(others[0].comment == "not to be touched");
        assert(others[0].cueCount == 2);
        std::cout << "case 17 (a shared filename does not hand over another track's row) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all metadata_store_test cases passed\n";
    // ---- case 18: an unreadable length and how many rows its key names ----
    //
    // The same rule domain::matchTracks applies. A track whose length could
    // not be read can only be compared on its key, so it lands on a stored
    // row only when the key names that one row: then there is nothing to
    // tell apart, and refusing would store the same track twice. Under a key
    // naming two rows -- the radio edit and the extended mix -- it matches
    // neither and gets a row of its own, because merging it into either
    // would hand one mix the other's cues.
    {
        const fs::path db18 = root / "local-18" / "metadata.db";
        MetadataStore metadata(db18);

        Track known = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        known.cues = {hotCue(1, 1000.0)};
        store(metadata, {known}, sourceFor(stick, "RV2", CatalogOld));
        assert(metadata.trackCount() == 1);

        Track unknownLength = known;
        unknownLength.durationSeconds = 0.0;
        unknownLength.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0)};
        store(metadata, {unknownLength}, sourceFor(stick, "RV2", CatalogNew));
        // One row still, and it took the new cue: the unknown length stood
        // aside because the key names only that row.
        assert(metadata.trackCount() == 1);
        const auto rows = metadata.browse("", 10, 0);
        assert(rows.size() == 1 && rows[0].cueCount == 2);
        std::cout << "case 18 (an unreadable length lands on the one row its key names) OK\n";
    }
    {
        const fs::path db18b = root / "local-18b" / "metadata.db";
        MetadataStore metadata(db18b);

        Track radioEdit = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        radioEdit.durationSeconds = 210.0;
        Track extended = radioEdit;
        extended.sourceId = "Erste-extended";
        extended.filePath = pathToUtf8(stick / "Contents/Kalte Nacht/Erste (Extended).mp3");
        extended.filename = "Erste (Extended).mp3";
        extended.durationSeconds = 480.0;
        store(metadata, {radioEdit, extended}, sourceFor(stick, "RV2", CatalogOld));
        assert(metadata.trackCount() == 2);

        Track unknownLength = radioEdit;
        unknownLength.sourceId = "Erste-unknown";
        unknownLength.filePath = pathToUtf8(stick / "Contents/Kalte Nacht/Erste (Club).mp3");
        unknownLength.filename = "Erste (Club).mp3";
        unknownLength.durationSeconds = 0.0;
        unknownLength.cues = {hotCue(3, 3000.0)};
        store(metadata, {unknownLength}, sourceFor(stick, "RV2", CatalogNew));
        // Neither mix took it: it is a third row, and both originals kept
        // the cue counts they had.
        assert(metadata.trackCount() == 3);
        for (const auto &row : metadata.browse("", 10, 0)) {
            if (row.durationSeconds == 210.0 || row.durationSeconds == 480.0) {
                assert(row.cueCount == 0);
            }
        }
        std::cout << "case 18b (an unreadable length under a key naming two rows merges into neither) OK\n";
    }

    // ---- case 18c: backing up the same stick again does not pile up rows ----
    //
    // The review finding this guards. Two mixes under one artist and title,
    // both with an unreadable length: the first backup stores two rows. The
    // second backup's key then names two rows, lengths cannot choose, and
    // without a tie-breaker neither row was chosen -- so both were inserted
    // again, on every run, with the second run's cues merged into nothing.
    // The same file on the same stick settles which row is which.
    {
        const fs::path db18c = root / "local-18c" / "metadata.db";
        MetadataStore metadata(db18c);

        Track radioEdit = sampleTrack(stick, "Contents/Kalte Nacht/Erste.mp3", "Erste");
        radioEdit.durationSeconds = 0.0;
        radioEdit.cues = {hotCue(1, 1000.0)};
        Track extended = radioEdit;
        extended.sourceId = "Erste-extended";
        extended.filePath = pathToUtf8(stick / "Contents/Kalte Nacht/Erste (Extended).mp3");
        extended.filename = "Erste (Extended).mp3";
        extended.cues = {hotCue(1, 5000.0)};

        store(metadata, {radioEdit, extended}, sourceFor(stick, "RV2", CatalogOld));
        assert(metadata.trackCount() == 2);

        // Again, with one more cue on the radio edit.
        radioEdit.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0)};
        store(metadata, {radioEdit, extended}, sourceFor(stick, "RV2", CatalogNew));
        store(metadata, {radioEdit, extended}, sourceFor(stick, "RV2", CatalogNewest));
        assert(metadata.trackCount() == 2 && "a re-backup of the same two files must reuse their rows");

        int twoCues = 0;
        for (const auto &row : metadata.browse("", 10, 0)) {
            if (row.cueCount == 2) {
                twoCues++;
            }
        }
        assert(twoCues == 1 && "the radio edit's new cue merged into its own row, not into nothing");
        std::cout << "case 18c (a re-backup of two unknown-length mixes reuses their rows) OK\n";
    }

    // ---- case 19: a copy whose length cannot be read, stored alone ----
    // Seen on a real stick: 17 recordings filed twice, one copy with a
    // length and one without. Whether the key names one track or two is a
    // fact about the stick, so it must not change with what was ticked.
    {
        const fs::path db19 = root / "local-19" / "metadata.db";
        MetadataStore metadata(db19);
        Track withLength = sampleTrack(stick, "Contents/Kalte Nacht/Neunzehn.mp3", "Neunzehn");
        withLength.cues = {hotCue(1, 1000.0)};
        Track noLength = sampleTrack(stick, "Contents/Kalte Nacht/Copies/Neunzehn-2.mp3", "Neunzehn");
        noLength.durationSeconds = 0.0;
        noLength.cues = {hotCue(1, 7000.0)};

        MetadataSource source = sourceFor(stick);
        source.wholeStick = {withLength, noLength};
        store(metadata, {withLength}, source);
        assert(metadata.trackCount() == 1);

        store(metadata, {noLength}, source);
        assert(metadata.trackCount() == 2 && "the key names two tracks on the stick: the copy without a length gets its own row");
        const auto rows = metadata.browse("", 10, 0);
        bool withLengthKept = false;
        for (const auto &row : rows) {
            if (row.relativePath == "Contents/Kalte Nacht/Neunzehn.mp3") {
                withLengthKept = row.cueCount == 1 && row.durationSeconds > 0.0;
            }
        }
        assert(withLengthKept && "the recording's own row keeps its file and its cues");
        std::cout << "case 19 (a no-length copy stored alone does not merge into its recording's row) OK\n";
    }

    // ---- case 19b: the other copy may be in a library that did not read --
    {
        MetadataStore metadata(root / "local-19b" / "metadata.db");
        Track withLength = sampleTrack(stick, "Contents/Kalte Nacht/Neunzehn.mp3", "Neunzehn");
        withLength.cues = {hotCue(1, 1000.0)};
        store(metadata, {withLength}, sourceFor(stick));
        Track noLength = sampleTrack(stick, "Contents/Kalte Nacht/Copies/Neunzehn-2.mp3", "Neunzehn");
        noLength.durationSeconds = 0.0;
        noLength.cues = {hotCue(1, 7000.0)};

        MetadataSource source = sourceFor(stick);
        source.wholeStick = {noLength};
        assert(metadata.rowIdsFor({noLength}, source).at(0) != 0 && "all read: it is the one its key names");
        source.libraryUnread = true;
        assert(metadata.rowIdsFor({noLength}, source).at(0) == 0 && "a library unread: not known to be that one (#647)");
        store(metadata, {noLength}, source);
        assert(metadata.trackCount() == 2);
        // By its file it is known all the same, and so is one with a length.
        assert(metadata.rowIdsFor({noLength}, source).at(0) != 0 && metadata.rowIdsFor({withLength}, source).at(0) != 0);
        std::cout << "case 19b (a no-length track beside a library that did not read) OK\n";
    }

    // ---- case 19c: read again with the library's date unchanged --------
    // Engine's rating filled a blank while rekordbox, with another one, did not
    // read (#647). At the next look the date says nothing about which of the
    // two is newer: rekordbox's is offered as a question, neither taken by
    // itself nor passed over.
    {
        MetadataStore metadata(root / "local-19c" / "metadata.db");
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Neunzehn-c.mp3", "Neunzehn C");
        track.rating.reset();
        const auto source = sourceFor(stick, "FIRST", CatalogMid);
        store(metadata, {track}, source);
        Track engines = track;
        engines.rating = 4;
        seabass::domain::leaveWhatTheBackupHas(engines, metadata.readAll().at(0), true);
        store(metadata, {engines}, source);
        assert(metadata.readAll().at(0).rating == 4 && "a blank is filled");

        Track whole = track;
        whole.rating = 2;
        const auto look = [&](std::int64_t libraryDate) {
            return seabass::domain::planMetadataBackup({whole}, metadata.readAll(), libraryDate).proposals;
        };
        const auto same = look(CatalogMid);
        assert(same.size() == 1 && same[0].ratingOffered && same[0].replaced.rating == 4);
        assert(same[0].replaced.orderUnknown && same[0].replaced.conflict && "a question, which Select All leaves");
        const auto later = look(CatalogNew);
        assert(later.size() == 1 && later[0].ratingOffered && !later[0].replaced.orderUnknown);
        assert(metadata.readAll().at(0).rating == 4 && "and nothing is taken by looking");
        std::cout << "case 19c (a library that reads again with the same date is asked about) OK\n";
    }

    // ---- case 20: a cover the stick no longer holds -------------------
    {
        const fs::path present = root / "present-cover.jpg";
        const fs::path empty = root / "empty-cover.jpg";
        writeFile(present, "JPEGDATA");
        writeFile(empty, "");
        assert(MetadataStore::canTakeArtwork(pathToUtf8(present)));
        assert(!MetadataStore::canTakeArtwork(pathToUtf8(stick / "PIONEER" / "Artwork" / "gone.jpg")));
        assert(!MetadataStore::canTakeArtwork(pathToUtf8(empty)));
        assert(!MetadataStore::canTakeArtwork(""));
        std::cout << "case 20 (a missing or empty cover cannot be taken in) OK\n";
    }

    // ---- case 21: a stray cue is never taken into the store ----------
    //
    // A memory cue inside the first second is a fault Library Health
    // cleans off a stick, not work anyone did. Storing one would hand it
    // straight back on the next restore, and would let it count towards
    // "which side has more cues" when the two disagree.
    {
        const fs::path strayDb = root / "strays" / "metadata.db";
        MetadataStore metadata(strayDb);
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Dritte.mp3", "Dritte");
        CuePoint stray;
        stray.kind = CuePoint::Kind::Memory;
        stray.positionMs = 340;  // where Engine's own analysis lands one
        // A hot cue at the start is noise on the same terms as a memory
        // cue there, and neither is taken in.
        track.cues = {stray, hotCue(1, 0.0), memoryCue(48'000.0)};

        const auto summary = store(metadata, {track}, sourceFor(stick));
        assert(summary.cuesStored == 1 && "both cues at the start stay on the stick");
        const auto rows = metadata.browse("Dritte", 10, 0);
        assert(rows.size() == 1 && rows[0].cueCount == 1);
        for (const auto &cue : metadata.cuesFor(rows[0].id)) {
            assert(cue.positionMs >= 1000.0);
        }
        std::cout << "case 21 (a stray memory cue at 0:00 never enters the store) OK\n";
    }

    // ---- case 22: opening an older store cleans the noise out of it --
    //
    // Phantom cues went in before the store knew to refuse them: one per
    // un-cued Engine track, at minus a fraction of a millisecond, shown
    // in the browse list as "Memory cue at --:--" and offered back by
    // every restore. Filtering the way in and the way out still leaves
    // them sitting in the file, counted; they are noise, so opening the
    // store is where they go.
    {
        const fs::path oldDb = root / "noisy" / "metadata.db";
        {
            MetadataStore metadata(oldDb);
            Track track = sampleTrack(stick, "Contents/Kalte Nacht/Vierte.mp3", "Vierte");
            track.cues = {hotCue(1, 64'000.0)};
            store(metadata, {track}, sourceFor(stick));
        }
        // Reach in as the old code did, then put the version back so the
        // next open has something to migrate.
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            const char *insert = "INSERT INTO cues (track_id, kind, hot_number, position_ms, color, comment, "
                                 "is_loop, loop_end_ms) SELECT id, 'memory', 0, -0.0226757, '', '', 0, 0 FROM tracks";
            assert(sqlite3_exec(raw, insert, nullptr, nullptr, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(raw, "UPDATE schema_version SET version = 2", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(raw);
        }

        MetadataStore reopened(oldDb);
        const auto rows = reopened.browse("Vierte", 10, 0);
        assert(rows.size() == 1);
        assert(rows[0].cueCount == 1 && "the phantom is gone from the count");
        const auto cues = reopened.cuesFor(rows[0].id);
        assert(cues.size() == 1 && cues[0].kind == CuePoint::Kind::Hot && "and from the cue list");
        std::cout << "case 22 (opening an older store deletes the phantom cues it took in) OK\n";
    }

    // ---- case 22b: ...and only the phantoms --------------------------
    //
    // The migration used to delete every non-loop cue in the first
    // second, which is not what the phantoms are: they sit a fraction of
    // a millisecond BEFORE the track. A cue at 0.5 s is a "track start"
    // pad a DJ set on purpose, and whether it counts as noise is the
    // "Ignore cues at 0:00" preference -- which the migration ran without
    // asking, once, on the one copy that may outlive the stick.
    {
        const fs::path oldDb = root / "noisy-but-kept" / "metadata.db";
        {
            MetadataStore metadata(oldDb);
            Track track = sampleTrack(stick, "Contents/Kalte Nacht/Fuenfte.mp3", "Fuenfte");
            track.cues = {hotCue(1, 64'000.0)};
            store(metadata, {track}, sourceFor(stick));
        }
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            const char *phantom = "INSERT INTO cues (track_id, kind, hot_number, position_ms, color, comment, "
                                  "is_loop, loop_end_ms) SELECT id, 'memory', 0, -0.0226757, '', '', 0, 0 FROM tracks";
            const char *startPad = "INSERT INTO cues (track_id, kind, hot_number, position_ms, color, comment, "
                                   "is_loop, loop_end_ms) SELECT id, 'memory', 0, 500.0, '', '', 0, 0 FROM tracks";
            assert(sqlite3_exec(raw, phantom, nullptr, nullptr, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(raw, startPad, nullptr, nullptr, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(raw, "UPDATE schema_version SET version = 2", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(raw);
        }

        MetadataStore reopened(oldDb);
        const auto rows = reopened.browse("Fuenfte", 10, 0);
        assert(rows.size() == 1);
        const auto cues = reopened.cuesFor(rows[0].id);
        const bool padKept = std::any_of(cues.begin(), cues.end(), [](const CuePoint &c) {
            return c.kind == CuePoint::Kind::Memory && c.positionMs == 500.0;
        });
        const bool phantomGone = std::none_of(cues.begin(), cues.end(), [](const CuePoint &c) { return c.positionMs < 0; });
        assert(phantomGone && "the phantom still goes");
        assert(padKept && "a memory cue half a second in is the DJ's, not the migration's to delete");
        std::cout << "case 22b (the migration takes the phantoms and leaves a cue in the first second) OK\n";
    }

    // ---- case 23: the migration's own safety net ---------------------
    //
    // Migrating 2 -> 3 deletes rows, and this database is the one place
    // that may hold cues no stick has any more, so a copy is taken
    // beside it first. That copy failing used to be ignored and the
    // deletion ran regardless -- a net that is allowed to not be there.
    //
    // The failure is arranged with a dangling symlink: fs::exists()
    // follows it and says no, so the copy is attempted, and the copy
    // cannot create a file inside a directory that is not there. The
    // store's own folder stays writable throughout, so SQLite is not
    // what fails here -- which is the point, since a read-only folder
    // would have stopped the migration for an unrelated reason and
    // proved nothing.
#if !defined(_WIN32)
    {
        const fs::path oldDb = root / "no-room-to-copy" / "metadata.db";
        {
            MetadataStore metadata(oldDb);
            Track track = sampleTrack(stick, "Contents/Kalte Nacht/Fuenfte.mp3", "Fuenfte");
            track.cues = {hotCue(1, 64'000.0)};
            store(metadata, {track}, sourceFor(stick));
        }
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            const char *insert = "INSERT INTO cues (track_id, kind, hot_number, position_ms, color, comment, "
                                 "is_loop, loop_end_ms) SELECT id, 'memory', 0, -0.0226757, '', '', 0, 0 FROM tracks";
            assert(sqlite3_exec(raw, insert, nullptr, nullptr, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(raw, "UPDATE schema_version SET version = 2", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(raw);
        }

        fs::path beside = oldDb;
        beside += ".before-schema-4";
        fs::create_symlink(oldDb.parent_path() / "no-such-folder" / "somewhere.db", beside);

        bool refused = false;
        try {
            MetadataStore reopened(oldDb);
        } catch (const std::exception &e) {
            refused = true;
            assert(std::string(e.what()).find("migration was not") != std::string::npos);
        }
        assert(refused && "a migration whose copy failed must not run");

        // And the rows it would have deleted are still there, which is
        // the assertion that matters: the store is intact and a later
        // open, once the copy can be made, still has something to
        // migrate.
        fs::remove(beside);
        int cueRows = 0;
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            sqlite3_stmt *statement = nullptr;
            assert(sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM cues", -1, &statement, nullptr) == SQLITE_OK);
            assert(sqlite3_step(statement) == SQLITE_ROW);
            cueRows = sqlite3_column_int(statement, 0);
            sqlite3_finalize(statement);
            sqlite3_close(raw);
        }
        assert(cueRows == 2 && "the phantom is still there, so nothing was migrated");

        // Now that the copy can be made, the same open migrates, which
        // proves the refusal above was about the copy and not about
        // anything else in this fixture.
        MetadataStore reopened(oldDb);
        assert(fs::exists(beside));
        const auto rows = reopened.browse("Fuenfte", 10, 0);
        assert(rows.size() == 1 && rows[0].cueCount == 1);
        std::cout << "case 23 (a migration whose safety copy failed does not run) OK\n";
    }
#endif

    // ---- case 24: asking how much is stored changes nothing ----------
    //
    // storedTrackCountIfPresent() answers a button that greys itself out,
    // so it must neither create a database nor migrate one: no file is
    // 0 and stays no file, a file that is not a database is 0, and a real
    // store answers its count without being opened for writing.
    {
        const fs::path dir = root / "count-only";
        fs::create_directories(dir);
        assert(MetadataStore::storedTrackCountIfPresent(dir / "absent.db") == 0);
        assert(!fs::exists(dir / "absent.db"));

        writeFile(dir / "garbage.db", std::string(4096, 'x'));
        assert(MetadataStore::storedTrackCountIfPresent(dir / "garbage.db") == 0);

        const fs::path real = dir / "metadata.db";
        {
            MetadataStore metadata(real);
            Track a = sampleTrack(stick, "Contents/Count/A.mp3", "Count A");
            Track b = sampleTrack(stick, "Contents/Count/B.mp3", "Count B");
            store(metadata, {a, b}, sourceFor(stick));
        }
        const auto before = fs::last_write_time(real);
        assert(MetadataStore::storedTrackCountIfPresent(real) == 2);
        assert(fs::last_write_time(real) == before);
        std::cout << "case 24 (counting a store on disk creates and changes nothing) OK\n";
    }

    // ---- case 25: a database from a newer Seabass --------------------
    //
    // Stamped with a version above this build's. Case 11 shows a working
    // store comes back; this pins what happens to the newer file: renamed
    // aside under its own version number, byte for byte what it was.
    {
        const fs::path newerDb = root / "newer" / "metadata.db";
        fs::create_directories(newerDb.parent_path());
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(newerDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw, "CREATE TABLE schema_version (version INTEGER NOT NULL);"
                                     "INSERT INTO schema_version (version) VALUES (5);"
                                     "CREATE TABLE future_things (x TEXT);"
                                     "INSERT INTO future_things (x) VALUES ('from a later build');",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        std::ifstream in(newerDb, std::ios::binary);
        const std::string newerBytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();

        MetadataStore metadata(newerDb);
        assert(metadata.trackCount() == 0);  // a clean store, not the newer one read wrongly
        int superseded = 0;
        for (const auto &entry : fs::directory_iterator(newerDb.parent_path())) {
            const std::string name = pathToUtf8(entry.path().filename());
            if (name.rfind("metadata.db.superseded-5-", 0) == 0) {
                ++superseded;
                std::ifstream aside(entry.path(), std::ios::binary);
                const std::string asideBytes((std::istreambuf_iterator<char>(aside)),
                                             std::istreambuf_iterator<char>());
                assert(asideBytes == newerBytes);
                assert(name.find(':') == std::string::npos);  // no colon: NTFS would read a stream name
            }
        }
        assert(superseded == 1);
        std::cout << "case 25 (a newer store is moved aside under its version, untouched) OK\n";
    }

#if !defined(_WIN32)
    // ---- case 26: ...and when it cannot be moved aside ---------------
    //
    // A folder that refuses the rename: the store refuses to open, with
    // the reason, and the newer file is where it was. Opening over it
    // would lose it; carrying on without a store would hide that.
    if (::geteuid() == 0) {
        std::cout << "case 26 skipped: running as root, so a read-only folder refuses nothing\n";
    } else {
        const fs::path newerDb = root / "newer-stuck" / "metadata.db";
        fs::create_directories(newerDb.parent_path());
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(newerDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw, "CREATE TABLE schema_version (version INTEGER NOT NULL);"
                                     "INSERT INTO schema_version (version) VALUES (7);",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        fs::permissions(newerDb.parent_path(), fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace);
        std::string message;
        try {
            MetadataStore metadata(newerDb);
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        fs::permissions(newerDb.parent_path(), fs::perms::owner_all, fs::perm_options::replace);
        assert(message.rfind("metadata store: found a database written by another version of Seabass and could "
                             "not move it aside: ",
                             0)
               == 0);
        std::size_t entries = 0;
        for (const auto &entry : fs::directory_iterator(newerDb.parent_path())) {
            (void)entry;
            ++entries;
        }
        assert(entries == 1 && fs::exists(newerDb));
        std::cout << "case 26 (a newer store that cannot be moved aside is refused, and kept) OK\n";
    }
#endif

    // ---- case 27: a database that cannot be opened at all ------------
    //
    // Its folder cannot exist, because a file is in the way.
    {
        const fs::path blocker = root / "blocked";
        writeFile(blocker, "a file where a folder has to be");
        std::string message;
        try {
            MetadataStore metadata(blocker / "metadata.db");
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        assert(message.rfind("metadata store: ", 0) == 0);
        assert(message.find("unable to open") != std::string::npos);
        std::cout << "case 27 (a store whose folder cannot exist is refused) OK\n";
    }

    // ---- case 28: a migration that fails part-way is rolled back -------
    //
    // A version-2 store, and a trigger that refuses the migration's
    // DELETE of the phantom cue: the open fails with SQLite's reason, the
    // store is still version 2 with every cue it had, and the safety copy
    // is there. With the obstacle gone the same file migrates.
    {
        const fs::path oldDb = root / "migration-rollback" / "metadata.db";
        {
            MetadataStore metadata(oldDb);
            Track track = sampleTrack(stick, "Contents/Rollback/Track.mp3", "Rollback");
            track.cues = {hotCue(1, 32'000.0)};
            store(metadata, {track}, sourceFor(stick));
        }
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw,
                                "INSERT INTO cues (track_id, kind, hot_number, position_ms, color, comment, is_loop, "
                                "loop_end_ms) SELECT id, 'memory', 0, -0.0226757, '', '', 0, 0 FROM tracks;"
                                "UPDATE schema_version SET version = 2;"
                                "CREATE TRIGGER refuse_cue_delete BEFORE DELETE ON cues "
                                "BEGIN SELECT RAISE(ABORT, 'planted: cues may not be deleted'); END;",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        std::string message;
        const long fdsBefore = openDescriptors();
        try {
            MetadataStore metadata(oldDb);
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        assert(message.find("planted: cues may not be deleted") != std::string::npos);
        // The constructor threw, so no destructor runs: the connection it
        // had opened is closed on the way out, or it stays open for the
        // life of the process, one more every time the page asks again.
        assert(openDescriptors() == fdsBefore);

        int version = 0;
        int cueRows = 0;
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(oldDb).c_str(), &raw) == SQLITE_OK);
            sqlite3_stmt *statement = nullptr;
            assert(sqlite3_prepare_v2(raw, "SELECT version FROM schema_version", -1, &statement, nullptr) == SQLITE_OK);
            assert(sqlite3_step(statement) == SQLITE_ROW);
            version = sqlite3_column_int(statement, 0);
            sqlite3_finalize(statement);
            assert(sqlite3_prepare_v2(raw, "SELECT COUNT(*) FROM cues", -1, &statement, nullptr) == SQLITE_OK);
            assert(sqlite3_step(statement) == SQLITE_ROW);
            cueRows = sqlite3_column_int(statement, 0);
            sqlite3_finalize(statement);
            assert(sqlite3_exec(raw, "DROP TRIGGER refuse_cue_delete", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(raw);
        }
        assert(version == 2 && "the version bump was rolled back with the rest");
        assert(cueRows == 2 && "and so was every deletion");
        fs::path beside = oldDb;
        beside += ".before-schema-4";
        assert(fs::exists(beside));

        MetadataStore reopened(oldDb);
        const auto rows = reopened.browse("Rollback", 10, 0);
        assert(rows.size() == 1 && rows[0].cueCount == 1);
        std::cout << "case 28 (a migration that fails part-way leaves the store as it was) OK\n";
    }

    // ---- case 29: a backup run that fails part-way is rolled back ------
    //
    // The second of two new tracks is refused by a trigger: the run
    // throws, and the first one, already inserted inside the same
    // transaction, is not there afterwards. The store stays usable.
    {
        const fs::path failDb = root / "store-rollback" / "metadata.db";
        MetadataStore metadata(failDb);
        Track kept = sampleTrack(stick, "Contents/Rollback/Kept.mp3", "Already Stored");
        store(metadata, {kept}, sourceFor(stick));
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(failDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw,
                                "CREATE TRIGGER refuse_poison BEFORE INSERT ON tracks WHEN NEW.title = 'Poison' "
                                "BEGIN SELECT RAISE(ABORT, 'planted: no poison'); END;",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        Track first = sampleTrack(stick, "Contents/Rollback/First.mp3", "First Of Two");
        first.cues = {hotCue(1, 1'000.0)};
        Track poison = sampleTrack(stick, "Contents/Rollback/Poison.mp3", "Poison");
        std::string message;
        try {
            metadata.store({first, poison}, sourceFor(stick), NullProgressReporter::instance(),
                           CancellationToken::none());
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        assert(message.find("planted: no poison") != std::string::npos);
        assert(metadata.trackCount() == 1);
        assert(metadata.trackCount("First Of Two") == 0);
        assert(metadata.browse("Already Stored", 10, 0).size() == 1);

        // Still a working store: the next run goes through.
        const auto summary = store(metadata, {first}, sourceFor(stick));
        assert(summary.tracksAdded == 1);
        assert(metadata.trackCount() == 2);
        std::cout << "case 29 (a backup run that fails part-way keeps none of it) OK\n";
    }

    // ---- case 30: a removal that fails part-way is rolled back ---------
    {
        const fs::path removeDb = root / "remove-rollback" / "metadata.db";
        MetadataStore metadata(removeDb);
        store(metadata,
              {sampleTrack(stick, "Contents/Remove/Goes.mp3", "Goes"),
               sampleTrack(stick, "Contents/Remove/Stays.mp3", "Stays")},
              sourceFor(stick));
        const auto goes = metadata.browse("Goes", 10, 0);
        const auto stays = metadata.browse("Stays", 10, 0);
        assert(goes.size() == 1 && stays.size() == 1);
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(removeDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw,
                                "CREATE TRIGGER refuse_removal BEFORE DELETE ON tracks WHEN OLD.title = 'Stays' "
                                "BEGIN SELECT RAISE(ABORT, 'planted: this one stays'); END;",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        assert(metadata.removeTracks({}) == 0);
        std::string message;
        try {
            metadata.removeTracks({goes[0].id, stays[0].id});
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        assert(message.find("planted: this one stays") != std::string::npos);
        assert(metadata.trackCount() == 2 && "the row deleted before the refusal came back too");
        assert(metadata.removeTracks({goes[0].id}) == 1);
        assert(metadata.trackCount() == 1);
        std::cout << "case 30 (a removal that fails part-way removes nothing) OK\n";
    }

    // ---- case 31: a later run brings what an earlier one lacked --------
    //
    // A row stored with no cover and no play count takes both from the
    // next run, and its playlists read back. The cover has no extension,
    // so it is kept as .jpg.
    {
        const fs::path laterDb = root / "later-fill" / "metadata.db";
        MetadataStore metadata(laterDb);
        Track bare = sampleTrack(stick, "Contents/Later/Track.mp3", "Filled Later");
        store(metadata, {bare}, sourceFor(stick));
        auto rows = metadata.browse("Filled Later", 10, 0);
        assert(rows.size() == 1 && rows[0].artworkPath.empty() && !rows[0].playCount.has_value());

        const fs::path coverWithoutExtension = stick / "PIONEER" / "Artwork" / "cover-no-extension";
        writeFile(coverWithoutExtension, "an image with no extension");
        Track fuller = bare;
        fuller.artworkPath = pathToUtf8(coverWithoutExtension);
        fuller.playCount = 5;
        fuller.playlists = {PlaylistMembership{"Warm Up", 2}};
        const auto summary = store(metadata, {fuller}, sourceFor(stick, "RV2", CatalogNew));
        assert(summary.tracksUpdated == 1);
        assert(summary.artworkFilesAdded == 1);
        assert(summary.artworkBytesAdded == std::string("an image with no extension").size());

        rows = metadata.browse("Filled Later", 10, 0);
        assert(rows.size() == 1);
        assert(rows[0].playCount == 5);
        assert(pathFromUtf8(rows[0].artworkPath).extension() == ".jpg");
        assert(fs::exists(pathFromUtf8(rows[0].artworkPath)));
        assert(metadata.artworkBytesOnDisk() == std::string("an image with no extension").size());
        const auto playlists = metadata.playlistsFor(rows[0].id);
        assert(playlists.size() == 1 && playlists[0].name == "Warm Up" && playlists[0].position == 2);
        std::cout << "case 31 (a later run fills the cover and play count an earlier one lacked) OK\n";
    }

#if !defined(_WIN32)
    // ---- case 32: a cover that cannot be copied does not cost the row --
    if (::geteuid() == 0) {
        std::cout << "case 32 skipped: running as root, so a read-only folder refuses nothing\n";
    } else {
        const fs::path noCopyDb = root / "no-cover-copy" / "metadata.db";
        MetadataStore metadata(noCopyDb);
        fs::create_directories(metadata.artworkDir());
        fs::permissions(metadata.artworkDir(), fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace);
        const fs::path coverFile = stick / "PIONEER" / "Artwork" / "refused.png";
        writeFile(coverFile, "a cover the store cannot copy");
        Track track = sampleTrack(stick, "Contents/NoCopy/Track.mp3", "No Copy");
        track.artworkPath = pathToUtf8(coverFile);
        track.cues = {hotCue(2, 8'000.0)};
        const auto summary = store(metadata, {track}, sourceFor(stick));
        fs::permissions(metadata.artworkDir(), fs::perms::owner_all, fs::perm_options::replace);
        assert(summary.tracksAdded == 1);
        assert(summary.artworkFilesAdded == 0);
        const auto rows = metadata.browse("No Copy", 10, 0);
        assert(rows.size() == 1 && rows[0].cueCount == 1);
        assert(rows[0].artworkPath.empty() && "no half-written cover is pointed at");
        assert(metadata.artworkBytesOnDisk() == 0);
        std::cout << "case 32 (a cover that cannot be copied is dropped, the track and its cues kept) OK\n";
    }
#endif

    // ---- case 33: a file in the database's place that is not one ------
    //
    // Damaged, or something else saved under the name. It is moved aside
    // like a database from another version, never deleted, and a clean
    // store opens in its place. It used to be opened in place, and every
    // open after that refused with "file is not a database".
    {
        const fs::path garbageDb = root / "garbage" / "metadata.db";
        const std::string garbage(4096, 'x');
        writeFile(garbageDb, garbage);
        MetadataStore metadata(garbageDb);
        assert(metadata.trackCount() == 0);
        store(metadata, {sampleTrack(stick, "Contents/Garbage/Track.mp3", "After Garbage")}, sourceFor(stick));
        assert(metadata.trackCount() == 1);
        int asideCount = 0;
        for (const auto &entry : fs::directory_iterator(garbageDb.parent_path())) {
            const std::string name = pathToUtf8(entry.path().filename());
            if (name.rfind("metadata.db.superseded--1-", 0) == 0) {
                ++asideCount;
                std::ifstream aside(entry.path(), std::ios::binary);
                const std::string asideBytes((std::istreambuf_iterator<char>(aside)),
                                             std::istreambuf_iterator<char>());
                assert(asideBytes == garbage);
            }
        }
        assert(asideCount == 1);
        // A memory cue at 0:00 is left out on the way in (the preference's
    // default), and the summary says how many were.
    {
        MetadataStore metadata(db);
        writeFile(stick / "Contents" / "Kalte Nacht" / "Dritte.mp3", "audio");
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Dritte.mp3", "Dritte");
        track.cues = {memoryCue(0.0), memoryCue(45000.0), hotCue(1, 60000.0)};
        const auto summary = store(metadata, {track}, sourceFor(stick));
        assert(summary.cuesStored == 2 && "the two real cues");
        assert(summary.cuesAtStartLeftOut == 1 && "and the one at 0:00 counted as left out");
        std::cout << "case (a cue at 0:00 is left out of the store and counted) OK\n";
    }

    std::cout << "case 33 (a file that is not a database is moved aside, and a clean store opens) OK\n";
    }

    // ---- case 34: the shift an Engine row's cues were read with (#50) --
    //
    // The Engine reader moves an MP3's cues onto rekordbox's timeline by
    // the file's lead-in shift (Track::cueTimelineShiftMs); a restore has
    // to take exactly that back off. So a row whose cues came from Engine
    // records the shift they carry, and one whose cues came from anywhere
    // else records none. A store written before this (schema 3) held
    // Engine's positions as Engine stores them: those rows read as shift 0.
    {
        const fs::path db = root / "engine-shift" / "metadata.db";
        Track engine = sampleTrack(stick, "Contents/Shift/Engine.mp3", "Engine Row");
        engine.format = "engine";
        engine.cueTimelineShiftMs = 2257.0 * 1000.0 / 44100.0;
        engine.cues = {hotCue(1, 5000.0 + engine.cueTimelineShiftMs)};
        Track rekordbox = sampleTrack(stick, "Contents/Shift/Rekordbox.mp3", "Rekordbox Row");
        rekordbox.cues = {hotCue(1, 7000.0)};
        auto shiftOf = [](MetadataStore &metadata, const std::string &title) {
            for (const Track &t : metadata.readAll()) {
                if (t.title == title) {
                    return t.storedEngineCueShiftMs;
                }
            }
            assert(false && "row not found");
            return std::optional<double>();
        };
        {
            MetadataStore metadata(db);
            store(metadata, {engine, rekordbox}, sourceFor(stick));
            const auto engineShift = shiftOf(metadata, "Engine Row");
            assert(engineShift && *engineShift == engine.cueTimelineShiftMs);
            assert(!shiftOf(metadata, "Rekordbox Row").has_value());
        }
        // The same rows as a schema-3 store had them: no column.
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
            char *error = nullptr;
            const int rc = sqlite3_exec(raw,
                                        "ALTER TABLE tracks DROP COLUMN cue_engine_shift_ms;"
                                        "UPDATE schema_version SET version = 3;",
                                        nullptr, nullptr, &error);
            if (rc != SQLITE_OK) {
                std::cerr << "could not make the store a schema-3 one: " << (error ? error : "?") << "\n";
            }
            sqlite3_free(error);
            assert(rc == SQLITE_OK);
            sqlite3_close(raw);
        }
        MetadataStore reopened(db);
        const auto oldEngine = shiftOf(reopened, "Engine Row");
        assert(oldEngine && *oldEngine == 0.0 && "an Engine row from before the column holds raw positions");
        assert(!shiftOf(reopened, "Rekordbox Row").has_value());
        std::cout << "case 34 (an Engine row records the shift its cues carry; older ones read as raw) OK\n";
    }

    // ---- case 35: cues an earlier build misread on a marked Engine row --
    //
    // A row Engine's rekordbox import left unplayed holds its cues on
    // rekordbox's timeline. An earlier build added the file's shift to
    // them anyway and stored them that much late, with that shift. The
    // same row read now (Track::engineCuesOnRekordboxTimeline) compares
    // equal within the tolerance: its places replace the stored ones and
    // the shift goes (NULL), labels, colours and authored_at stay. A
    // reading without the flag changes nothing; a real difference is the
    // merge rule's, as ever. Through the backup plan, as the page backs up:
    // the plan offers what store() is then given.
    {
        const fs::path db = root / "engine-retime" / "metadata.db";
        const double shiftMs = 2257.0 * 1000.0 / 44100.0;
        auto oldReading = [&](const std::string &title, double positionMs) {
            Track t = sampleTrack(stick, "Contents/Retime/" + title + ".mp3", title);
            t.format = "engine";
            t.cueTimelineShiftMs = shiftMs;
            CuePoint cue = hotCue(1, positionMs + shiftMs, "#00FF00");
            cue.comment = "drop";
            t.cues = {cue};
            return t;
        };
        auto newReading = [&](const std::string &title, std::vector<CuePoint> cues, bool flagged) {
            Track t = sampleTrack(stick, "Contents/Retime/" + title + ".mp3", title);
            t.format = "engine";
            t.cueTimelineShiftMs = flagged ? 0.0 : shiftMs;
            t.engineCuesOnRekordboxTimeline = flagged;
            t.cues = std::move(cues);
            return t;
        };
        auto rowOf = [](MetadataStore &metadata, const std::string &title) {
            for (const Track &t : metadata.readAll()) {
                if (t.title == title) {
                    return t;
                }
            }
            assert(false && "row not found");
            return Track();
        };
        auto authoredAt = [&](const std::string &title) {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            sqlite3_prepare_v2(raw, "SELECT authored_at FROM tracks WHERE title = ?", -1, &stmt, nullptr);
            sqlite3_bind_text(stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
            std::string at;
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                at = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
            return at;
        };
        auto ageAuthored = [&] {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw, "UPDATE tracks SET authored_at = '2020-02-02T00:00:00Z'", nullptr, nullptr,
                                nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        };
        MetadataStore metadata(db);
        // A backup as the page runs it: planned against the store, and
        // only the tracks the plan offers handed to store().
        seabass::infrastructure::local::MetadataBackupSummary lastSummary;
        auto backUp = [&](const Track &incoming, std::int64_t catalogModifiedAt) {
            const auto plan = seabass::domain::planMetadataBackup({incoming}, metadata.readAll(), catalogModifiedAt);
            std::vector<Track> staged;
            for (const auto &proposal : plan.proposals) {
                staged.push_back(proposal.stickTrack);
            }
            lastSummary = {};
            if (!staged.empty()) {
                lastSummary = store(metadata, staged, sourceFor(stick, "RV2", catalogModifiedAt));
            }
            return plan;
        };
        // "Nudged": a copy stored from another stick, shift and all, whose
        // cue a DJ moved 120 ms (within the tolerance) after it was read.
        store(metadata,
              {oldReading("Misread", 5000.0), oldReading("Differs", 5000.0), oldReading("Unflagged", 5000.0),
               oldReading("Nudged", 5120.0), oldReading("Stray", 5000.0)},
              sourceFor(stick, "RV2", CatalogOld));
        // "Stray": as an older build stored it, with a stray memory cue
        // before the start beside the misread one (a store took those in
        // before they were kept out).
        {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(db).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw,
                                "INSERT INTO cues (track_id, kind, hot_number, position_ms) "
                                "SELECT id, 'memory', 0, -1 FROM tracks WHERE title = 'Stray'",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(raw);
        }
        ageAuthored();
        {
            const Track stored = rowOf(metadata, "Misread");
            assert(stored.storedEngineCueShiftMs && std::abs(*stored.storedEngineCueShiftMs - shiftMs) < 1e-9);
            assert(std::abs(stored.cues.at(0).positionMs - (5000.0 + shiftMs)) < 1e-9);
        }

        // (1) Flagged, the same cue at its place on rekordbox's timeline,
        // with no colour and no label of its own.
        CuePoint plain = hotCue(1, 5000.0, "");
        {
            const auto plan = backUp(newReading("Misread", {plain}, true), CatalogMid);
            assert(plan.proposals.size() == 1 && plan.proposals.front().cueTimingCorrected
                   && !plan.proposals.front().cuesOffered && "offered as cue timing to correct");
            assert(lastSummary.tracksUpdated == 1 && lastSummary.tracksUnchanged == 0
                   && "the corrected track counts as changed");
            const Track stored = rowOf(metadata, "Misread");
            std::cout << "case 35: misread cue now at " << stored.cues.at(0).positionMs << " ms, shift "
                      << (stored.storedEngineCueShiftMs ? std::to_string(*stored.storedEngineCueShiftMs) : "none")
                      << "\n";
            assert(stored.cues.size() == 1 && std::abs(stored.cues[0].positionMs - 5000.0) < 1e-9);
            assert(!stored.storedEngineCueShiftMs.has_value());
            assert(stored.cues[0].color == "#00FF00" && stored.cues[0].comment == "drop" && "label and colour kept");
            assert(authoredAt("Misread") == "2020-02-02T00:00:00Z" && "not the DJ's edit");
        }

        // (2) The same reading without the flag: nothing changes.
        {
            const auto plan = backUp(newReading("Unflagged", {plain}, false), CatalogMid);
            assert(plan.proposals.empty() && plan.alreadyCurrent == 1);
            const Track stored = rowOf(metadata, "Unflagged");
            assert(std::abs(stored.cues.at(0).positionMs - (5000.0 + shiftMs)) < 1e-9);
            assert(stored.storedEngineCueShiftMs && std::abs(*stored.storedEngineCueShiftMs - shiftMs) < 1e-9);
            assert(authoredAt("Unflagged") == "2020-02-02T00:00:00Z");
        }

        // (1b) The same with a stray stored beside it: the stray is not
        // compared, and the correction leaves it out, as a cue write would.
        {
            assert(rowOf(metadata, "Stray").cues.size() == 2);
            const auto plan = backUp(newReading("Stray", {plain}, true), CatalogMid);
            assert(plan.proposals.size() == 1 && plan.proposals.front().cueTimingCorrected);
            const Track stored = rowOf(metadata, "Stray");
            assert(stored.cues.size() == 1 && std::abs(stored.cues[0].positionMs - 5000.0) < 1e-9);
            assert(!stored.storedEngineCueShiftMs.has_value());
        }

        // (2b) Flagged and within the tolerance, but not by the stored
        // shift: a real edit, not a misreading. Left as stored.
        {
            const auto plan = backUp(newReading("Nudged", {plain}, true), CatalogMid);
            assert(plan.proposals.empty() && plan.alreadyCurrent == 1);
            const Track stored = rowOf(metadata, "Nudged");
            std::cout << "case 35: nudged cue stays at " << stored.cues.at(0).positionMs << " ms\n";
            assert(std::abs(stored.cues.at(0).positionMs - (5120.0 + shiftMs)) < 1e-9 && "the nudged cue kept");
            assert(stored.storedEngineCueShiftMs && std::abs(*stored.storedEngineCueShiftMs - shiftMs) < 1e-9);
        }

        // (3) Flagged, but a cue beyond the tolerance: the merge rule's.
        // An older catalog loses, so the stored copy stays as it was; a
        // newer one wins, and its cues come in on rekordbox's timeline.
        const std::vector<CuePoint> elsewhere = {hotCue(1, 9000.0, "")};
        {
            const auto plan = backUp(newReading("Differs", elsewhere, true), 1'500'000'000);
            assert(plan.proposals.empty() && "the stored copy wins, nothing offered");
            const Track stored = rowOf(metadata, "Differs");
            assert(std::abs(stored.cues.at(0).positionMs - (5000.0 + shiftMs)) < 1e-9 && "the stored copy kept");
            assert(stored.storedEngineCueShiftMs && std::abs(*stored.storedEngineCueShiftMs - shiftMs) < 1e-9);
        }
        {
            const auto plan = backUp(newReading("Differs", elsewhere, true), CatalogNewest);
            assert(plan.proposals.size() == 1 && plan.proposals.front().cuesOffered
                   && !plan.proposals.front().cueTimingCorrected);
            const Track stored = rowOf(metadata, "Differs");
            assert(std::abs(stored.cues.at(0).positionMs - 9000.0) < 1e-9 && "the newer catalog's cue");
            assert(!stored.storedEngineCueShiftMs.has_value());
        }
        std::cout << "case 35 (cues an earlier build misread on a marked Engine row are put right) OK\n";
    }

    // ---- case 36: cues that are Engine's alone (#280) -----------------
    {
        const fs::path marksDb = root / "marks" / "metadata.db";
        const auto rows = [](const std::vector<CuePoint> &rekordbox, const std::vector<CuePoint> &engine) {
            CatalogRowRef one{"rekordbox", "1"};
            one.cues = rekordbox;
            CatalogRowRef two{"engine", "2"};
            two.cues = engine;
            return std::vector<CatalogRowRef>{one, two};
        };
        // rekordbox: pad 1, pad 2 on the memory cue at 60 s, two memory
        // cues. Engine: a pad for the other memory cue, a pad of the
        // player's, a main cue of its own.
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Marken.mp3", "Marken");
        const std::vector<CuePoint> rekordbox = {hotCue(1, 32000.0), hotCue(2, 60000.0), memoryCue(60000.0), memoryCue(90000.0)};
        const std::vector<CuePoint> engine = {hotCue(1, 32000.0), hotCue(2, 60000.0), hotCue(3, 90000.0), hotCue(4, 120000.0),
                                              memoryCue(150000.0)};
        track.cues = {hotCue(1, 32000.0), hotCue(2, 60000.0), hotCue(3, 90000.0), hotCue(4, 120000.0),
                      memoryCue(60000.0), memoryCue(90000.0), memoryCue(150000.0)};
        track.catalogRows = rows(rekordbox, engine);
        const auto with = [](std::vector<CuePoint> cues, const CuePoint &more) {
            cues.push_back(more);
            return cues;
        };
        const auto enginesOwn = [&] {
            MetadataStore metadata(marksDb);
            std::string out;
            const auto kept = metadata.readAll();
            for (const CuePoint &cue : kept.at(0).engineCues) {
                out += std::to_string(std::lround(cue.positionMs / 1000.0)) + (cue.kind == CuePoint::Kind::Hot ? "h " : "m ");
            }
            return out;
        };
        const auto backUp = [&](const Track &now, bool ticked) {
            MetadataStore metadata(marksDb);
            auto source = sourceFor(stick);
            source.wholeStick = {now};
            return store(metadata, ticked ? std::vector<Track>{now} : std::vector<Track>{}, source);
        };
        const auto sql = [&](const char *statement) {
            sqlite3 *raw = nullptr;
            assert(sqlite3_open(pathToUtf8(marksDb).c_str(), &raw) == SQLITE_OK);
            assert(sqlite3_exec(raw, statement, nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(raw);
        };
        backUp(track, true);
        assert(enginesOwn() == "90h 150m ");

        // rekordbox lost its pads, then everything: what is known stays.
        Track less = track;
        less.catalogRows = rows({memoryCue(60000.0), memoryCue(90000.0)}, engine);
        backUp(less, true);
        assert(enginesOwn() == "90h 150m " && "pad 2 was rekordbox's too");
        less.catalogRows = rows({}, engine);
        backUp(less, true);
        assert(enginesOwn() == "90h 150m ");

        // A restore then: rekordbox gets its own and the player's pad.
        Track bare = track;
        bare.cues = {memoryCue(60000.0), memoryCue(90000.0)};
        bare.catalogRows = rows(bare.cues, {});
        {
            MetadataStore metadata(marksDb);
            const auto plan = seabass::domain::planMetadataRestore({bare}, metadata.readAll(), 1);
            assert(plan.size() == 1 && plan.front().cuesOffered);
            const auto &proposal = plan.front();
            assert(proposal.cuesFor("rekordbox").size() == 5);
            const auto forEngine = proposal.cuesFor("engine");
            assert(forEngine.size() == 5 && "four pads and Engine's own main cue");
            // Only rekordbox on the stick: Engine's are not missing.
            Track alone = track;
            alone.cues = rekordbox;
            alone.cues.push_back(hotCue(4, 120000.0));
            alone.catalogRows = {CatalogRowRef{"rekordbox", "1"}};
            alone.catalogRows.front().cues = alone.cues;
            assert(seabass::domain::planMetadataRestore({alone}, metadata.readAll(), 1).empty());
        }

        // Another stick, rekordbox alone, has pad 3 as its own: one more
        // cue for rekordbox, and no longer Engine's alone.
        Track theirs = track;
        theirs.cues = with(with(rekordbox, hotCue(4, 120000.0)), hotCue(3, 90000.0));
        theirs.catalogRows = {CatalogRowRef{"rekordbox", "1"}};
        theirs.catalogRows.front().cues = theirs.cues;
        backUp(theirs, true);
        assert(enginesOwn() == "150m ");

        // A database of 1.0 has no such table and every cue in one list.
        // Those stay there: rekordbox may have had them and lost them.
        sql("INSERT INTO cues SELECT * FROM engine_cues WHERE kind = 'memory'; DROP TABLE engine_cues");
        assert(enginesOwn().empty());
        backUp(track, true);
        assert(enginesOwn().empty());
        less.catalogRows = rows({memoryCue(60000.0), memoryCue(90000.0)}, engine);
        backUp(less, true);
        assert(enginesOwn().empty() && "pad 2 stays rekordbox's to get back");
        // Nor a pad that was stored and is now at a memory cue.
        less.cues[1].positionMs = 90000.0;
        less.cues[2].positionMs = 60000.0;
        std::vector<CuePoint> swapped = engine;
        swapped[1].positionMs = 90000.0;
        swapped[2].positionMs = 60000.0;
        less.catalogRows = rows({memoryCue(60000.0), memoryCue(90000.0)}, swapped);
        backUp(less, true);
        assert(enginesOwn().empty());
        for (const auto &entry : fs::directory_iterator(marksDb.parent_path())) {
            assert(pathToUtf8(entry.path().filename()).find("superseded") == std::string::npos);
        }
        // Both lists are on one timeline, whichever of the two is written:
        // a restore moves them by the one shift of the row.
        {
            const fs::path shiftDb = root / "marks-shift" / "metadata.db";
            Track file = sampleTrack(stick, "Contents/Kalte Nacht/Versatz.mp3", "Versatz");
            file.format = "engine";
            file.bpm = 128.0;
            file.cueTimelineShiftMs = 26.0;
            // Engine has `own` where rekordbox has the same pad elsewhere.
            const auto keep = [&](const std::vector<CuePoint> &shared, const CuePoint &own, std::int64_t writtenAt) {
                file.cues = shared;
                file.catalogRows = rows(shared, with({shared[0]}, own));
                file.catalogRows[1].cueTimelineShiftMs = file.cueTimelineShiftMs;
                MetadataStore metadata(shiftDb);
                store(metadata, {file}, sourceFor(stick, "RV2", writtenAt));
                const Track kept = metadata.readAll().at(0);
                assert(kept.engineCues.size() == 1);
                return kept;
            };
            Track kept = keep({hotCue(1, 32026.0), hotCue(2, 50026.0)}, hotCue(2, 90026.0), CatalogMid);
            assert(std::abs(kept.engineCues[0].positionMs - 90026.0) < 0.5);

            // The same cues read without a shift: nothing of `cues` is
            // written, Engine's moved pad comes in on the stored timeline.
            file.cueTimelineShiftMs = 0.0;
            kept = keep({hotCue(1, 32000.0), hotCue(2, 50000.0)}, hotCue(2, 100000.0), CatalogMid + 10000000);
            assert(std::abs(kept.cues.at(0).positionMs - 32026.0) < 0.5);
            const double moved = kept.engineCues[0].positionMs;

            // `cues` change, Engine's pad does not: it moves along.
            kept = keep({hotCue(1, 32000.0), hotCue(2, 50000.0), hotCue(3, 70000.0)}, hotCue(2, 100000.0), CatalogMid + 20000000);
            assert(kept.cues.size() == 3 && std::abs(kept.cues.at(0).positionMs - 32000.0) < 0.5);
            std::cout << "  Engine's pad at " << moved << ", then " << kept.engineCues[0].positionMs << std::endl;
            assert(std::abs(moved - 100026.0) < 0.5 && std::abs(kept.engineCues[0].positionMs - 100000.0) < 0.5);

            // rekordbox read alone, with one more cue: no Engine row says
            // what the shift is, and Engine's pad stays where it was.
            file.format = "rekordbox";
            file.cues.push_back(hotCue(4, 80000.0));
            file.catalogRows.pop_back();
            MetadataStore metadata(shiftDb);
            store(metadata, {file}, sourceFor(stick, "RV2", CatalogMid + 30000000));
            assert(std::abs(metadata.readAll().at(0).engineCues.at(0).positionMs - 100000.0) < 0.5);
        }
        std::cout << "case 36 (cues that are Engine's alone) OK\n";
    }

    // ---- case 37: a cover whose read stops partway is not kept (#296) --
    //
    // As on a damaged stick: the read ends early as the end of the file
    // does. The part that came used to be kept under its own hash and
    // named as the track's cover, and since a row with a cover keeps it,
    // no later run fetched the whole one. Now nothing is kept, the run
    // says so, and the next run takes the cover once it reads whole.
    {
        const fs::path cutDb = root / "cover-cut-short" / "metadata.db";
        MetadataStore metadata(cutDb);
        const fs::path coverFile = stick / "PIONEER" / "Artwork" / "cut-short.jpg";
        writeFile(coverFile, "a cover whose read stops at a bad sector");
        Track track = sampleTrack(stick, "Contents/CutShort/Track.mp3", "Cut Short");
        track.artworkPath = pathToUtf8(coverFile);
        track.cues = {hotCue(1, 4'000.0)};
        {
            const seabass::testing::ReadStops stops(coverFile, 9);
            const auto summary = store(metadata, {track}, sourceFor(stick));
            assert(summary.tracksAdded == 1);
            assert(summary.artworkFilesAdded == 0 && "part of a cover is not kept");
            assert(summary.artworkProblems.size() == 1);
            const std::string &said = summary.artworkProblems.front();
            assert(said.find("cut-short.jpg") != std::string::npos && said.find("9 of its") != std::string::npos
                   && said.find("next backup tries it again") != std::string::npos);
            assert(said.find("--") == std::string::npos && said.find("\u2014") == std::string::npos);
            const auto rows = metadata.browse("Cut Short", 10, 0);
            assert(rows.size() == 1 && rows[0].cueCount == 1 && "the track and its cues are kept");
            assert(rows[0].artworkPath.empty() && "no cover is named for it");
            assert(metadata.artworkBytesOnDisk() == 0);
        }
        const auto again = store(metadata, {track}, sourceFor(stick));
        assert(again.artworkFilesAdded == 1 && again.artworkProblems.empty());
        const auto rows = metadata.browse("Cut Short", 10, 0);
        assert(rows.size() == 1 && !rows[0].artworkPath.empty());
        assert(metadata.artworkBytesOnDisk() == std::string("a cover whose read stops at a bad sector").size());
        std::cout << "case 37 (a cover whose read stops partway is not kept, and is taken whole later) OK\n";
    }

    // ---- case 38: the .DAT cue list is kept with the cues it came with (#377)
    //
    // rekordbox writes one cue at different places in the .DAT and the
    // .EXT. A restore after the .EXT alone is lost compares the .DAT now
    // with the .DAT list kept at backup time, so the list must belong to
    // the very cues stored: written with them, added by a reading that
    // finds them as they are, and left alone by any other reading.
    {
        const fs::path datDb = root / "dat-cue-list" / "metadata.db";
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Liste.mp3", "Liste");
        const std::vector<CuePoint> ext = {hotCue(1, 32000.0), hotCue(2, 60000.0)};
        const std::vector<CuePoint> dat = {hotCue(1, 31948.0), hotCue(2, 59948.0)};
        const std::string datFile = "PIONEER/USBANLZ/P01A/0000ABCD/ANLZ0000.DAT";
        std::string keptFile;
        const auto keptList = [&] {
            MetadataStore metadata(datDb);
            const auto rows = metadata.browse("Liste", 10, 0);
            assert(rows.size() == 1);
            const auto list = metadata.datCuesFor(rows[0].id, &keptFile);
            const auto all = metadata.readAll();
            assert(all.size() == 1 && all[0].datCues.has_value() == list.has_value());
            assert(all[0].datCuesFile == keptFile);
            assert(list.has_value() != keptFile.empty() && "a kept list names its file, and only a kept one");
            if (list) {
                assert(all[0].datCues->size() == list->size());
            }
            return list;
        };
        const auto backUp = [&](const Track &now, std::int64_t at) {
            MetadataStore metadata(datDb);
            store(metadata, {now}, sourceFor(stick, "RV2", at));
        };

        // Stored without a list (a backup of an older build, or a reading
        // without a .DAT): none is made up.
        track.cues = ext;
        backUp(track, CatalogMid);
        assert(!keptList().has_value() && "no list without a marker");

        // A list that does not say which analysis file it was read from
        // is not kept: no restore could tell which .DAT to compare.
        track.datCues = dat;
        backUp(track, CatalogMid);
        assert(!keptList().has_value() && "no list without its file");

        // The same cues read again, now with the list and its file: it is
        // added, with the file.
        track.datCuesFile = datFile;
        backUp(track, CatalogMid);
        auto list = keptList();
        assert(list && list->size() == 2 && std::abs(list->at(0).positionMs - 31948.0) < 0.5);
        assert(keptFile == datFile);

        // A reading the cues only resemble (40 ms off, inside half a
        // beat): the stored cues stay, and so does their list.
        Track resembling = track;
        resembling.cues = {hotCue(1, 32040.0), hotCue(2, 60040.0)};
        resembling.datCues = std::vector<CuePoint>{hotCue(1, 31000.0), hotCue(2, 59000.0)};
        backUp(resembling, CatalogNew);
        list = keptList();
        assert(list && std::abs(list->at(0).positionMs - 31948.0) < 0.5 && "a resembling reading leaves the list");

        // A reading without a list leaves the one kept.
        Track bare = track;
        bare.datCues.reset();
        backUp(bare, CatalogNew);
        assert(keptList().has_value());

        // Cues that change take their own list along...
        Track moved = track;
        moved.cues = {hotCue(1, 45000.0), hotCue(2, 60000.0)};
        moved.datCues = std::vector<CuePoint>{hotCue(1, 44948.0), hotCue(2, 59948.0)};
        backUp(moved, CatalogNewest);
        list = keptList();
        assert(list && std::abs(list->at(0).positionMs - 44948.0) < 0.5);
        {
            MetadataStore metadata(datDb);
            const auto rows = metadata.browse("Liste", 10, 0);
            assert(std::abs(metadata.cuesFor(rows[0].id).at(0).positionMs - 45000.0) < 0.5);
        }

        // A build that does not know the list (a 1.0.x sharing the store)
        // writes the cues alone. A new colour or comment moves no cue: the
        // list stays theirs.
        rawExec(datDb, "UPDATE cues SET color = '#FF0000', comment = 'Drop' WHERE position_ms = 45000.0");
        list = keptList();
        assert(list && std::abs(list->at(0).positionMs - 44948.0) < 0.5 && "a colour leaves the list");

        // A cue it moves leaves a list that belongs to other cues: none
        // is read, though its rows are still there.
        rawExec(datDb, "UPDATE cues SET position_ms = 46000.0 WHERE position_ms = 45000.0");
        assert(!keptList().has_value() && "a list of cues another build replaced is not read");
        assert(rawText(datDb, "SELECT COUNT(*) FROM dat_cues") == "2");
        rawExec(datDb, "UPDATE cues SET position_ms = 45000.0 WHERE position_ms = 46000.0");
        assert(keptList().has_value() && "the very cues back, the list is theirs again");

        // ...and when the new reading has none, the old list goes, as it
        // belongs to cues no longer stored.
        Track movedBare = moved;
        movedBare.cues = {hotCue(1, 50000.0), hotCue(2, 60000.0)};
        movedBare.datCues.reset();
        backUp(movedBare, CatalogNewest + 1000);
        assert(!keptList().has_value() && "a list of cues no longer stored is dropped");
        std::cout << "case 38 (the .DAT cue list is kept with the cues it came with) OK\n";
    }

    // ---- case 39: cues at a guessed sample rate are not stored (#437) -------
    //
    // A 48 kHz file Engine has not analysed, unreadable now: its cue at
    // 2500 ms reads as 2721.
    {
        const fs::path guessDb = root / "guess" / "metadata.db";
        const auto rowOf = [&](const std::string &format, const std::string &title, std::vector<CuePoint> cues) {
            Track row = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            row.format = format;
            row.cues = std::move(cues);
            return row;
        };
        CuePoint guess = hotCue(1, 2721.0);
        guess.guessedRateOf = pathToUtf8(stick / "Contents/Kalte Nacht/Geraten.mp3");
        const auto storedOf = [&](MetadataStore &metadata, const std::string &title) {
            for (const Track &one : metadata.readAll()) {
                if (one.title == title) {
                    return one;
                }
            }
            assert(false && "the track is stored");
            return Track{};
        };
        // As the scan does: unread first, then folded.
        const auto scanned = [](std::vector<Track> rows) {
            seabass::domain::takeGuessedCuesAsUnread(rows);
            return seabass::application::collapseCatalogRows(rows);
        };
        MetadataStore metadata(guessDb);

        // An earlier list stays, though the stick is newer and has more cues.
        store(metadata, scanned({rowOf("engine", "Geraten", {hotCue(1, 2500.0)})}), sourceFor(stick, "RV2", CatalogMid));
        store(metadata, scanned({rowOf("engine", "Geraten", {guess, hotCue(2, 0.0)})}), sourceFor(stick, "RV2", CatalogNew));
        Track kept = storedOf(metadata, "Geraten");
        assert(kept.cues.size() == 1 && kept.cues[0].positionMs == 2500.0);

        // rekordbox's cues for the same file are stored, and nothing of Engine's.
        const auto both = scanned({rowOf("rekordbox", "Beide", {hotCue(1, 2500.0), memoryCue(9000.0)}),
                                   rowOf("engine", "Beide", {guess})});
        assert(both.size() == 1);
        store(metadata, both, sourceFor(stick, "RV2", CatalogNew));
        kept = storedOf(metadata, "Beide");
        assert(kept.cues.size() == 2 && kept.engineCues.empty());
        assert(std::none_of(kept.cues.begin(), kept.cues.end(), [](const CuePoint &cue) { return cue.positionMs == 2721.0; }));

        // One that gets to the store with its mark is not written either.
        store(metadata, {rowOf("engine", "Direkt", {guess})}, sourceFor(stick, "RV2", CatalogNew));
        assert(storedOf(metadata, "Direkt").cues.empty());
        store(metadata, {rowOf("engine", "Direkt", {hotCue(1, 2500.0)})}, sourceFor(stick, "RV2", CatalogNew));
        assert(storedOf(metadata, "Direkt").cues.size() == 1 && "the file readable again: stored");
        std::cout << "case 39 (cues at a guessed sample rate are not stored) OK\n";
    }

    // ---- case 40: cues kept while the stick's are unread keep their age -----
    //
    // A cue moved and the track played, then a backup while the cues cannot be
    // read. The new play count and rating carry the stick's date, the kept
    // cues their own: the moved one is taken once it can be read, though the
    // stick's date is still the same.
    {
        const fs::path agesDb = root / "ages" / "metadata.db";
        MetadataStore metadata(agesDb);
        // Dates: the first backup, another stick between, the DJ's stick.
        constexpr std::int64_t Before = CatalogOld;
        constexpr std::int64_t Between = CatalogMid;
        constexpr std::int64_t Now = CatalogNew;
        enum class Unread { Guess, Damaged, FileMissing };
        const auto storedOf = [&](const std::string &title) {
            for (const Track &one : metadata.readAll()) {
                if (one.title == title) {
                    return one;
                }
            }
            assert(false && "the track is stored");
            return Track{};
        };
        const auto offered = [&](const Track &track, std::int64_t at) {
            const auto plan = seabass::domain::planMetadataBackup({track}, metadata.readAll(), at);
            return !plan.proposals.empty();
        };
        for (const auto &[how, title] : {std::pair{Unread::Guess, std::string("Geraten")}, std::pair{Unread::Damaged, std::string("Kaputt")},
                                         std::pair{Unread::FileMissing, std::string("Fehlt")}}) {
            Track track = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            track.format = how == Unread::Guess ? "engine" : "rekordbox";
            track.cues = {hotCue(1, 2500.0)};
            track.rating = 2;
            track.playCount = 3;
            store(metadata, {track}, sourceFor(stick, "RV2", Before));
            assert(!storedOf(title).storedDates && "an ordinary backup dates the row as a whole");
            assert(!offered(track, Before) && !offered(track, Now) && "and offers nothing again");

            Track played = track;
            played.cues = {hotCue(1, 3500.0)};
            played.rating = 5;
            played.playCount = 4;
            std::vector<Track> rows = {played};
            if (how == Unread::Guess) {
                rows[0].cues[0].guessedRateOf = rows[0].filePath;
                assert(seabass::domain::takeGuessedCuesAsUnread(rows).size() == 1);
            } else {
                rows[0].cues.clear();
                (how == Unread::Damaged ? rows[0].cuesDamaged : rows[0].cueFileMissing) = true;
            }
            store(metadata, rows, sourceFor(stick, "RV2", Now));
            Track kept = storedOf(title);
            assert(kept.playCount == 4 && kept.rating == 5 && kept.metadataModifiedAt == Now);
            assert(kept.cues.size() == 1 && kept.cues[0].positionMs == 2500.0);
            assert(kept.datesOfFields().cues == Before && kept.datesOfFields().rating == Now);
            assert(!offered(rows[0], Now) && "unread still: nothing more to take");

            // Another stick from between the two, with an older rating and a
            // cue of its own: the rating stays, there and here.
            Track other = track;
            other.cues = {hotCue(1, 6000.0)};
            const auto restore = seabass::domain::planMetadataRestore({other}, metadata.readAll(), Between);
            assert(restore.size() == 1 && restore[0].ratingOffered && !restore[0].cuesOffered
                   && "the old cues do not go over that stick's newer ones");
            Track olderRating = track;
            store(metadata, {olderRating}, sourceFor(stick, "OTHER", Between));
            assert(storedOf(title).rating == 5 && storedOf(title).playCount == 4 && "an older rating never wins");
            assert(storedOf(title).datesOfFields().cues == Before);
            // The one with a cue of its own is newer than the kept one: taken,
            // and the rating stays as new as it was, on every stick (#441).
            store(metadata, {other}, sourceFor(stick, "OTHER", Between));
            kept = storedOf(title);
            assert(kept.cues.size() == 1 && kept.cues[0].positionMs == 6000.0 && kept.datesOfFields().cues == Between);
            assert(kept.rating == 5 && kept.metadataModifiedAt == Now && "the row's date does not go back");
            assert(!offered(other, Between));
            const auto rated = seabass::domain::planMetadataRestore({other}, metadata.readAll(), Between);
            assert(rated.size() == 1 && rated[0].ratingOffered && "still offered to that stick");
            Track third = other;
            third.rating = 1;
            assert(!offered(third, Between + 1000));
            store(metadata, {third}, sourceFor(stick, "THIRD", Between + 1000));
            assert(storedOf(title).rating == 5);

            // Readable again, the catalog as it was.
            assert(offered(played, Now));
            store(metadata, {played}, sourceFor(stick, "RV2", Now));
            kept = storedOf(title);
            assert(kept.cues.size() == 1 && kept.cues[0].positionMs == 3500.0 && "the moved cue is stored");
            assert(kept.datesOfFields().cues == Now && kept.metadataModifiedAt == Now && !offered(played, Now));
        }

        // Engine's own cue beside rekordbox's: each list has its age. The
        // rekordbox cue set while Engine's cannot be read is new, Engine's old.
        {
            const auto both = [&](std::vector<CuePoint> rekordbox, std::vector<CuePoint> engine, bool unread) {
                Track track = sampleTrack(stick, "Contents/Kalte Nacht/Beide.mp3", "Beide");
                track.cues = rekordbox;
                track.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "1"}, seabass::domain::CatalogRowRef{"engine", "2"}};
                track.catalogRows[0].cues = rekordbox;
                track.catalogRows[1].cues = unread ? std::vector<CuePoint>{} : engine;
                track.cuesDamaged = track.catalogRows[1].cuesDamaged = unread;
                return track;
            };
            store(metadata, {both({hotCue(1, 2500.0)}, {hotCue(1, 20000.0)}, false)}, sourceFor(stick, "RV2", Before));
            assert(storedOf("Beide").engineCues.size() == 1 && storedOf("Beide").engineCues[0].positionMs == 20000.0);
            const std::vector<CuePoint> more = {hotCue(1, 2500.0), hotCue(2, 40000.0)};
            store(metadata, {both(more, {}, true)}, sourceFor(stick, "RV2", Now));
            Track kept = storedOf("Beide");
            assert(kept.cues.size() == 2 && kept.engineCues.size() == 1);
            assert(kept.datesOfFields().cues == Now && kept.datesOfFields().engineCues == Before);
            store(metadata, {both(more, {hotCue(1, 30000.0)}, false)}, sourceFor(stick, "RV2", Now));
            kept = storedOf("Beide");
            assert(kept.engineCues.size() == 1 && kept.engineCues[0].positionMs == 30000.0 && "Engine's moved cue is stored");
        }

        // A build that does not know the table changed the row since: its
        // date speaks for the cues again.
        {
            Track track = sampleTrack(stick, "Contents/Kalte Nacht/Alt.mp3", "Alt");
            track.cues = {hotCue(1, 2500.0)};
            store(metadata, {track}, sourceFor(stick, "RV2", Before));
            track.cues.clear();
            track.cuesDamaged = true;
            track.rating = 4;
            store(metadata, {track}, sourceFor(stick, "RV2", Now));
            assert(storedOf("Alt").storedDates && storedOf("Alt").datesOfFields().cues == Before);
            rawExec(agesDb, "UPDATE tracks SET authored_at = '2026-10-10T00:00:00Z' WHERE title = 'Alt'");
            // Only the genre keeps its date: no other build writes one (#368).
            seabass::domain::StoredDates rowDated = seabass::domain::StoredDates::all(storedOf("Alt").metadataModifiedAt);
            rowDated.genre = Before;
            assert(storedOf("Alt").datesOfFields() == rowDated);
        }
        std::cout << "case 40 (cues kept while the stick's are unread keep their age) OK\n";
    }

    // ---- case 41: a store that can only be read, from before a table ------
    //
    // As 1.0 wrote it: none of the tables added since. It opens to be read,
    // without what they would hold, and no byte of it changes. Read-only by its
    // own header (byte 18, the write version: SQLite writes to none above 2).
    {
        const fs::path readDb = root / "read-only" / "metadata.db";
        Track track = sampleTrack(stick, "Contents/Kalte Nacht/Lesbar.mp3", "Lesbar");
        track.cues = {hotCue(1, 2500.0)};
        track.rating = 4;
        {
            MetadataStore metadata(readDb);
            store(metadata, {track}, sourceFor(stick));
        }
        rawExec(readDb, "DROP TABLE engine_cues; DROP TABLE dat_cues; DROP TABLE dat_cue_lists; DROP TABLE field_dates; DROP TABLE field_sources;"
                        "DROP TABLE analysis_parts; DROP TABLE analyses; DROP TABLE cue_origins;"
                        "DROP TABLE cue_origins_newer_named; DROP TABLE beat_grid_tables_version; DROP TABLE genres;");
        const auto bytes = [&] {
            std::ifstream in(readDb, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        std::string before = bytes();
        before[18] = 3;
        writeFile(readDb, before);
        {
            MetadataStore metadata(readDb);
            const auto stored = metadata.readAll();
            assert(stored.size() == 1 && stored[0].cues.size() == 1 && stored[0].rating == 4);
            assert(stored[0].engineCues.empty() && !stored[0].datCues);
            assert(stored[0].genreUnread && "no genre backed up in it");
            assert(metadata.valueOriginsBySourceId().empty() && "whose its values are is not known");
            Track bare = track;
            bare.cues.clear();
            const auto restore = seabass::domain::planMetadataRestore({bare}, stored, CatalogMid);
            assert(restore.size() == 1 && restore[0].cuesOffered && "Restore Metadata has the backup to offer");
            bool refused = false;
            try {
                track.comment = "new";
                store(metadata, {track}, sourceFor(stick, "RV2", CatalogNew));
            } catch (const std::runtime_error &) {
                refused = true;
            }
            assert(refused && "a backup into it says so, and is not half made");
        }
        assert(bytes() == before);

        // Another reason than read-only is not passed over: here an index has
        // the name the table needs.
        const fs::path takenDb = root / "name-taken" / "metadata.db";
        {
            MetadataStore metadata(takenDb);
        }
        rawExec(takenDb, "DROP TABLE field_dates; CREATE INDEX field_dates ON tracks(title);");
        bool threw = false;
        try {
            MetadataStore metadata(takenDb);
        } catch (const std::runtime_error &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 41 (a read-only store without the newer tables opens to be read) OK\n";
    }

    // ---- case 42: every field has the date of the stick it came from (#441) -
    {
        MetadataStore metadata(root / "field-dates" / "metadata.db");
        const auto track = [&](const std::string &title, std::optional<int> rating, const std::string &comment, std::vector<CuePoint> cues) {
            Track one = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            one.rating = rating;
            one.comment = comment;
            one.cues = std::move(cues);
            return one;
        };
        // Backs the track up and returns it as stored. The same backup again
        // has nothing to offer.
        const auto backUp = [&](const Track &one, std::int64_t at) {
            store(metadata, {one}, sourceFor(stick, "RV2", at));
            const auto rows = metadata.readAll();
            assert(seabass::domain::planMetadataBackup({one}, rows, at).proposals.empty());
            const auto found = std::find_if(rows.begin(), rows.end(), [&](const Track &row) { return row.title == one.title; });
            assert(found != rows.end());
            return *found;
        };

        // An older stick fills a blank comment, or brings more cues: the newer
        // rating keeps its date, and a stick from in between does not win.
        backUp(track("Luecke", 5, "", {}), CatalogNew);
        Track row = backUp(track("Luecke", 2, "from the old one", {}), CatalogOld);
        assert(row.rating == 5 && row.comment == "from the old one");
        assert(row.metadataModifiedAt == CatalogNew && row.datesOfFields().comment == CatalogOld);
        row = backUp(track("Luecke", 1, "from between", {}), CatalogMid);
        assert(row.rating == 5 && "the newer rating stays");
        assert(row.comment == "from between" && "over a comment that came from an older stick");

        backUp(track("Mehr", 5, "", {hotCue(1, 2500.0)}), CatalogNew);
        row = backUp(track("Mehr", 2, "", {hotCue(1, 2500.0), hotCue(2, 40000.0)}), CatalogOld);
        assert(row.cues.size() == 2 && row.rating == 5);
        row = backUp(track("Mehr", 1, "", {hotCue(1, 2500.0), hotCue(2, 50000.0)}), CatalogMid);
        assert(row.rating == 5 && row.cues.size() == 2 && row.cues[1].positionMs == 50000.0);

        // A rating filled in from an older stick is not as new as the row.
        backUp(track("Gefuellt", std::nullopt, "new", {}), CatalogNew);
        row = backUp(track("Gefuellt", 2, "", {}), CatalogOld);
        assert(row.rating == 2 && row.datesOfFields().rating == CatalogOld);
        row = backUp(track("Gefuellt", 4, "", {}), CatalogMid);
        assert(row.rating == 4 && row.comment == "new");

        // And a newer stick's goes over it, with its own date.
        row = backUp(track("Gefuellt", 3, "newest", {}), CatalogNewest);
        assert(row.rating == 3 && row.datesOfFields().rating == CatalogNewest && row.metadataModifiedAt == CatalogNewest);

        // What a newer stick has as well is not newer for it, whichever field
        // that stick changes: only that one refuses a stick from in between.
        const auto full = [&](const std::string &title, int rating, const std::string &comment, int played, double cueMs, double engineMs) {
            Track one = track(title, rating, comment, {hotCue(1, cueMs)});
            one.playCount = played;
            one.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "1"}, seabass::domain::CatalogRowRef{"engine", "2"}};
            one.catalogRows[0].cues = one.cues;
            one.catalogRows[1].cues = {hotCue(1, engineMs)};
            return one;
        };
        for (const bool played : {true, false}) {
            const std::string title = played ? "Gespielt" : "Bewertet";
            row = backUp(full(title, 3, "mine", 1, 2500.0, 20000.0), CatalogOld);
            assert(row.engineCues.size() == 1);
            row = backUp(full(title, played ? 3 : 4, "mine", played ? 2 : 1, 2500.0, 20000.0), CatalogNew);
            auto expected = seabass::domain::StoredDates::all(CatalogOld);
            (played ? expected.playCount : expected.rating) = CatalogNew;
            assert(row.datesOfFields() == expected && row.metadataModifiedAt == CatalogNew);
            row = backUp(full(title, 5, "between", 7, 6000.0, 30000.0), CatalogMid);
            assert(row.rating == (played ? 5 : 4) && row.comment == "between" && row.playCount == (played ? 2 : 7));
            assert(row.cues.size() == 1 && row.cues[0].positionMs == 6000.0);
            assert(row.engineCues.size() == 1 && row.engineCues[0].positionMs == 30000.0);
            assert(row.datesOfFields().cues == CatalogMid && row.datesOfFields().engineCues == CatalogMid);
            assert(row.metadataModifiedAt == CatalogNew && "the row's date does not go back");
        }
        // Nor where some cues are unread, or the stick has no date.
        backUp(full("Teils", 3, "mine", 1, 2500.0, 20000.0), CatalogOld);
        Track partly = full("Teils", 3, "mine", 2, 2500.0, 20000.0);
        partly.cuesDamaged = partly.catalogRows[1].cuesDamaged = true;
        row = backUp(partly, CatalogNew);
        assert(row.datesOfFields().cues == CatalogOld && row.datesOfFields().engineCues == CatalogOld);
        assert(row.datesOfFields().playCount == CatalogNew && row.datesOfFields().rating == CatalogOld);
        backUp(full("Undatiert", 3, "", 1, 2500.0, 20000.0), CatalogOld);
        row = backUp(full("Undatiert", 3, "filled", 1, 2500.0, 20000.0), 0);
        assert(row.comment == "filled" && row.datesOfFields().rating == CatalogOld && row.datesOfFields().cues == CatalogOld);

        // A stick without a date fills gaps and wins nothing, also not over
        // what another one without a date brought.
        backUp(track("Ohne", 5, "", {hotCue(1, 2500.0)}), 0);
        // Only the person says which goes: the plan asks, store() keeps its own.
        const auto undated = [&](const Track &one) {
            store(metadata, {one}, sourceFor(stick, "RV2", 0));
            const auto rows = metadata.readAll();
            const auto plan = seabass::domain::planMetadataBackup({one}, rows, 0);
            assert(plan.proposals.size() == 1 && plan.proposals[0].replaced.orderUnknown);
            return *std::find_if(rows.begin(), rows.end(), [&](const Track &kept) { return kept.title == one.title; });
        };
        row = undated(track("Ohne", 2, "filled", {hotCue(1, 9000.0)}));
        assert(row.rating == 5 && row.comment == "filled" && row.cues[0].positionMs == 2500.0);
        row = undated(track("Ohne", 1, "other", {hotCue(1, 7000.0)}));
        assert(row.rating == 5 && row.comment == "filled" && row.cues[0].positionMs == 2500.0);
        assert(row.metadataModifiedAt == 0 && row.datesOfFields().rating == 0 && "and is not dated with the clock (#658)");
        std::cout << "case 42 (every field has the date of the stick it came from) OK\n";
    }

    // ---- case 43: only a value that changes gets the stick's date (#441) ----
    {
        const fs::path changedDb = root / "only-changed" / "metadata.db";
        MetadataStore metadata(changedDb);
        const auto track = [&](const std::string &title, int rating, const std::string &comment) {
            Track one = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            one.rating = rating;
            one.comment = comment;
            return one;
        };
        const auto plan = [&](const Track &one, std::int64_t at) {
            return seabass::domain::planMetadataBackup({one}, metadata.readAll(), at).proposals;
        };
        const auto rowOf = [&](const std::string &title) {
            const auto rows = metadata.readAll();
            const auto found = std::find_if(rows.begin(), rows.end(), [&](const Track &row) { return row.title == title; });
            assert(found != rows.end());
            return *found;
        };

        // Stick A has 3 stars, stick B gets 4 later. Then A gets a comment and
        // is backed up: its 3 stars are no newer for that.
        const Track onA = track("Sterne", 3, "new");
        const Track onB = track("Sterne", 4, "old");
        store(metadata, {track("Sterne", 3, "old")}, sourceFor(stick, "A", CatalogOld));
        store(metadata, {onA}, sourceFor(stick, "A", CatalogNew));
        auto offered = plan(onB, CatalogMid);
        assert(offered.size() == 1 && offered[0].ratingOffered && offered[0].ratingConflict && "B's 4 stars are offered");
        assert(!offered[0].commentOffered && "its old comment is not");
        // Nor does a restore take them off B.
        for (const auto &back : seabass::domain::planMetadataRestore({onB}, metadata.readAll(), CatalogMid)) {
            assert(!back.ratingOffered);
        }
        store(metadata, {onB}, sourceFor(stick, "B", CatalogMid));
        assert(rowOf("Sterne").rating == 4 && rowOf("Sterne").comment == "new");

        // Had the 3 stars been A's newer choice, they are not lost: A offers
        // them again, and after that B's are not offered any more.
        offered = plan(onA, CatalogNew);
        assert(offered.size() == 1 && offered[0].ratingOffered && offered[0].ratingConflict);
        store(metadata, {onA}, sourceFor(stick, "A", CatalogNew));
        assert(rowOf("Sterne").rating == 3 && plan(onB, CatalogMid).empty() && plan(onA, CatalogNew).empty());

        // Back to an earlier value is a change like any other.
        store(metadata, {track("Zurueck", 3, "")}, sourceFor(stick, "A", CatalogOld));
        store(metadata, {track("Zurueck", 4, "")}, sourceFor(stick, "A", CatalogMid));
        store(metadata, {track("Zurueck", 3, "")}, sourceFor(stick, "A", CatalogNew));
        assert(rowOf("Zurueck").rating == 3 && rowOf("Zurueck").datesOfFields().rating == CatalogNew);
        assert(plan(track("Zurueck", 4, ""), CatalogNew - 1000).empty());

        // A row an older Seabass wrote has one date: what is not changed keeps it.
        store(metadata, {track("Frueher", 3, "old")}, sourceFor(stick, "A", CatalogOld));
        rawExec(changedDb, "UPDATE tracks SET rating = 5, authored_at = '2026-02-02T00:00:00Z' WHERE title = 'Frueher'");
        const std::int64_t then = rowOf("Frueher").metadataModifiedAt;
        assert(then > CatalogMid && then < CatalogNew && rowOf("Frueher").datesOfFields().rating == then
               && rowOf("Frueher").datesOfFields().genre == CatalogOld && "only the genre keeps its own date");
        store(metadata, {track("Frueher", 5, "new")}, sourceFor(stick, "A", CatalogNew));
        assert(rowOf("Frueher").datesOfFields().rating == then && rowOf("Frueher").datesOfFields().comment == CatalogNew);
        std::cout << "case 43 (only a value that changes gets the stick's date) OK\n";
    }

    // ---- case 44: which stick each value was taken from (#460) --------------
    {
        // Two file systems' UUIDs; "" is a stick with no id to trust, which
        // the store sees with its label and size only.
        const std::string StickA = "5D0A-11F2";
        const std::string StickB = "7C1E-90AB";
        const auto from = [&](const std::string &id, std::int64_t at) {
            MetadataSource source = sourceFor(stick, "RV2", at);
            source.strongId = id;
            source.libraryId = id.empty() ? "RV2-64000000000" : id;
            return source;
        };
        const auto track = [&](const std::string &title, std::optional<int> rating, const std::string &comment, double cueMs) {
            Track one = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            one.rating = rating;
            one.comment = comment;
            one.cues = {hotCue(1, cueMs)};
            return one;
        };
        // What backing `one` up from `id` would replace.
        const auto replaced = [&](MetadataStore &metadata, const Track &one, const std::string &id, std::int64_t at) {
            const auto plan = seabass::domain::planMetadataBackup({one}, metadata.readAll(), at,
                                                                  {id, metadata.valueOriginsBySourceId()});
            assert(plan.proposals.size() == 1);
            return plan.proposals[0].replaced;
        };
        const fs::path originsDb = root / "origins" / "metadata.db";
        {
            MetadataStore metadata(originsDb);

            // One stick, its own edits: ordinary updates, every time.
            store(metadata, {track("Eigen", 3, "old", 1000.0)}, from(StickA, CatalogOld));
            auto gone = replaced(metadata, track("Eigen", 4, "new", 9000.0), StickA, CatalogMid);
            assert(gone.cues == 1 && gone.rating == 3 && gone.comment == "old" && !gone.conflict);
            store(metadata, {track("Eigen", 4, "new", 9000.0)}, from(StickA, CatalogMid));
            gone = replaced(metadata, track("Eigen", 5, "newer", 20000.0), StickA, CatalogNew);
            assert(gone.any() && !gone.conflict);

            // On another stick each of them alone is a conflict.
            assert(replaced(metadata, track("Eigen", 1, "new", 9000.0), StickB, CatalogNew).conflict);
            assert(replaced(metadata, track("Eigen", 4, "other", 9000.0), StickB, CatalogNew).conflict);
            assert(replaced(metadata, track("Eigen", 4, "new", 30000.0), StickB, CatalogNew).conflict);

            // Taken by hand from there it is that stick's, and changed there
            // again an ordinary update. For the first one it is a conflict now.
            store(metadata, {track("Eigen", 1, "new", 9000.0)}, from(StickB, CatalogNew));
            gone = replaced(metadata, track("Eigen", 2, "new", 9000.0), StickB, CatalogNewest);
            assert(gone.rating == 1 && !gone.conflict);
            assert(replaced(metadata, track("Eigen", 5, "new", 9000.0), StickA, CatalogNewest).conflict);
            // Its cues and comment are still the first one's: moved cues go
            // unasked, but not with the other's rating beside them.
            gone = replaced(metadata, track("Eigen", 1, "mine", 30000.0), StickA, CatalogNewest);
            assert(gone.cues == 1 && gone.comment == "new" && !gone.rating && !gone.conflict);
            gone = replaced(metadata, track("Eigen", 5, "new", 30000.0), StickA, CatalogNewest);
            assert(gone.cues == 1 && gone.rating == 1 && gone.conflict);

            // A blank the other one filled is its own; what a stick only has
            // as well stays where it came from.
            store(metadata, {track("Gemischt", 3, "", 1000.0)}, from(StickA, CatalogOld));
            store(metadata, {track("Gemischt", 3, "filled", 1000.0)}, from(StickB, CatalogMid));
            assert(!replaced(metadata, track("Gemischt", 4, "filled", 1000.0), StickA, CatalogNew).conflict);
            assert(replaced(metadata, track("Gemischt", 3, "mine", 1000.0), StickA, CatalogNew).conflict);
            assert(replaced(metadata, track("Gemischt", 4, "filled", 1000.0), StickB, CatalogNew).conflict);

            // A play count is named and never a conflict.
            Track played = track("Gespielt", 3, "", 1000.0);
            played.playCount = 9;
            store(metadata, {played}, from(StickB, CatalogOld));
            played.playCount = 2;
            gone = replaced(metadata, played, StickA, CatalogMid);
            assert(gone.playCount == 9 && !gone.conflict);

            // A stick with no id of its own: nothing it brings is known to be
            // its, and nothing it replaces is.
            store(metadata, {track("Namenlos", 3, "", 1000.0)}, from("", CatalogOld));
            assert(rawText(originsDb, "SELECT count(*) FROM field_sources k JOIN tracks t ON t.id = k.track_id "
                                      "WHERE t.title = 'Namenlos'") == "0");
            assert(replaced(metadata, track("Namenlos", 4, "", 1000.0), "", CatalogMid).conflict);
            assert(replaced(metadata, track("Namenlos", 4, "", 1000.0), StickA, CatalogMid).conflict);
            store(metadata, {track("Eigen", 2, "", 9000.0)}, from("", CatalogNewest));
            assert(replaced(metadata, track("Eigen", 5, "new", 9000.0), StickB, CatalogNewest + 1000).conflict
                   && "the rating it took is no one's now");
            assert(!replaced(metadata, track("Eigen", 2, "mine", 9000.0), StickA, CatalogNewest + 1000).conflict
                   && "the comment it left is still the first one's");

            // A Seabass that does not know the table changed the row since.
            store(metadata, {track("Frueher", 3, "", 1000.0)}, from(StickA, CatalogOld));
            assert(!replaced(metadata, track("Frueher", 4, "", 1000.0), StickA, CatalogNew).conflict);
            rawExec(originsDb, "UPDATE tracks SET rating = 5, authored_at = '2026-02-02T00:00:00Z' WHERE title = 'Frueher'");
            assert(replaced(metadata, track("Frueher", 4, "", 1000.0), StickA, CatalogNew).conflict);
        }

        // Written with the row or not at all, and only for a row that changes.
        rawExec(originsDb, "CREATE TRIGGER no_origins BEFORE INSERT ON field_sources BEGIN SELECT RAISE(ABORT, 'no'); END;");
        {
            MetadataStore metadata(originsDb);
            store(metadata, {track("Gemischt", 3, "filled", 1000.0)}, from(StickB, CatalogNew));
            bool threw = false;
            try {
                store(metadata, {track("Gemischt", 5, "filled", 1000.0)}, from(StickB, CatalogNew));
            } catch (const std::runtime_error &) {
                threw = true;
            }
            assert(threw && rawText(originsDb, "SELECT rating FROM tracks WHERE title = 'Gemischt'") == "3");
        }
        std::cout << "case 44 (which stick each value was taken from) OK\n";

        // ---- case 45: a store from before that table (#460) -----------------
        // Two rows, one stored a single time and one again later, as the first
        // open of this Seabass finds them.
        const auto older = [&](const std::string &name, const std::string &id, const std::string &sql) {
            const fs::path db = root / name / "metadata.db";
            {
                MetadataStore metadata(db);
                store(metadata, {track("Einmal", 3, "", 1000.0), track("Zweimal", 3, "", 1000.0)}, from(id, CatalogOld));
            }
            rawExec(db, "DROP TABLE field_sources; UPDATE tracks SET first_seen = '2025-01-01T00:00:00Z', "
                        "updated_at = '2025-01-01T00:00:00Z';"
                        "UPDATE tracks SET updated_at = '2025-02-01T00:00:00Z' WHERE title = 'Zweimal';" + sql);
            return db;
        };
        const auto conflicts = [&](const fs::path &db, const std::string &title, const std::string &id) {
            MetadataStore metadata(db);
            return replaced(metadata, track(title, 4, "", 1000.0), id, CatalogMid).conflict;
        };

        // Only ever one stick: every value is its own, and stays so when a
        // second one comes.
        const fs::path one = older("one-stick", StickA, "");
        assert(!conflicts(one, "Einmal", StickA) && !conflicts(one, "Zweimal", StickA));
        assert(conflicts(one, "Einmal", StickB) && conflicts(one, "Zweimal", StickB));
        {
            MetadataStore metadata(one);
            store(metadata, {track("Neu", 3, "", 1000.0)}, from(StickB, CatalogOld));
        }
        assert(!conflicts(one, "Zweimal", StickA) && conflicts(one, "Neu", StickA));

        // Two sticks: only a row stored a single time is known.
        const std::string third = "INSERT INTO tracks (match_key, relative_path, filename, title, library_id, first_seen, "
                                  "updated_at) VALUES ('ta:third', 'x.mp3', 'x.mp3', 'x', '";
        const fs::path two = older("two-sticks", StickA, third + StickB + "', '2025-01-01', '2025-01-01');");
        assert(!conflicts(two, "Einmal", StickA) && conflicts(two, "Zweimal", StickA));
        assert(conflicts(two, "Einmal", StickB) && conflicts(two, "Zweimal", StickB));
        // Decided once: with the other stick's row gone it is no other store.
        rawExec(two, "DELETE FROM tracks WHERE title = 'x'");
        assert(conflicts(two, "Zweimal", StickA));

        // A second one told only by what was kept beside the rows, or by
        // anything that names none: it may be another's.
        const auto beside = [&](const std::string &name, const std::string &table, const std::string &stick) {
            const std::string cueRecord = "INSERT INTO cue_origins (track_id, stick, path_key, format, block, kept_order) "
                                          "SELECT id, '" + stick + "', 'x', 1, '', 1";
            const std::string analysis = "INSERT INTO analyses (track_id, library, content_sha, first_seen, last_seen, "
                                         "seen_order, stick) SELECT id, 'rekordbox', 'x', '2025-01-01', '2025-01-01', 1, '"
                + stick + "'";
            return older(name, StickA, (table == "analyses" ? analysis : cueRecord) + " FROM tracks WHERE title = 'Zweimal';");
        };
        for (const std::string table : {"analyses", "cue_origins"}) {
            const fs::path own = beside("own-" + table, table, StickA);
            assert(!conflicts(own, "Zweimal", StickA) && "its own, no second stick");
            const fs::path second = beside("second-" + table, table, StickB);
            assert(!conflicts(second, "Einmal", StickA) && conflicts(second, "Zweimal", StickA));
            const fs::path none = beside("none-" + table, table, "");
            assert(!conflicts(none, "Einmal", StickA) && conflicts(none, "Zweimal", StickA));
        }
        const fs::path unnamed = older("second-unnamed", StickA, third + "', '2025-01-01', '2025-01-01');");
        assert(!conflicts(unnamed, "Einmal", StickA) && conflicts(unnamed, "Zweimal", StickA));

        // Two sticks of one name and size look like one.
        const fs::path weak = older("label-only", "", "");
        assert(conflicts(weak, "Einmal", "RV2-64000000000") && conflicts(weak, "Zweimal", "RV2-64000000000"));
        assert(rawText(weak, "SELECT count(*) FROM field_sources") == "0");
        std::cout << "case 45 (whose the values of an older store are) OK\n";

        // ---- case 46: two windows on one store (#460) -----------------------
        {
            const fs::path db = root / "two-windows" / "metadata.db";
            MetadataStore here(db);
            store(here, {track("Eins", 3, "", 1000.0), track("Zwei", 3, "", 1000.0), track("Drei", 3, "", 1000.0)},
                  from(StickA, CatalogOld));
            // What stick A's list says of its tracks, newer than the store.
            const std::vector<Track> tracks = {track("Eins", 4, "", 1000.0), track("Zwei", 4, "", 1000.0),
                                               track("Drei", 4, "", 1000.0), track("Vier", 4, "", 1000.0)};
            MetadataSource source = from(StickA, CatalogNew);
            const auto plan = seabass::domain::planMetadataBackup(tracks, here.readAll(), CatalogNew, here.knownOriginsFor(StickA));
            assert(plan.proposals.size() == 4);
            for (const auto &p : plan.proposals) {
                assert(!p.replaced.conflict);
                source.replacesAsShown.push_back(p.replaced);
            }
            // Meanwhile another window backs up stick B, and A as it was a bit
            // earlier: another rating of "Eins", the same of "Zwei" with a
            // comment, A's own of "Drei", and "Vier" for the first time.
            MetadataStore there(db);
            store(there, {track("Eins", 5, "", 1000.0), track("Zwei", 3, "night", 1000.0), track("Vier", 1, "", 1000.0)},
                  from(StickB, CatalogMid));
            store(there, {track("Drei", 2, "", 1000.0)}, from(StickA, CatalogMid));
            const std::string before = rawText(db, "SELECT group_concat(title || rating || updated_at || library_id) FROM tracks "
                                                   "WHERE title <> 'Zwei'");

            const auto summary = store(here, tracks, source);
            assert((summary.leftAlone == std::vector<std::size_t>{0, 2, 3}) && summary.tracksUpdated == 1);
            assert(summary.rowIds[0] == 0 && summary.rowIds[1] != 0);
            assert(rawText(db, "SELECT group_concat(title || rating || updated_at || library_id) FROM tracks WHERE title <> 'Zwei'")
                       == before
                   && "left exactly as they are");
            assert(rawText(db, "SELECT rating || comment FROM tracks WHERE title = 'Zwei'") == "4night"
                   && "what its row said, and no more");

            // Read again and picked again, they go in.
            source.replacesAsShown.clear();
            for (const auto &p : seabass::domain::planMetadataBackup(tracks, here.readAll(), CatalogNew, here.knownOriginsFor(StickA))
                                     .proposals) {
                assert(p.replaced.conflict == (p.stickTrack.title != "Drei"));
                source.replacesAsShown.push_back(p.replaced);
            }
            assert(source.replacesAsShown.size() == 3);
            assert(store(here, {tracks[0], tracks[2], tracks[3]}, source).leftAlone.empty());
            assert(rawText(db, "SELECT count(*) FROM tracks WHERE rating = 4") == "4");
        }
        // A copy whose length cannot be read beside one of the same name: the
        // store knows it by its file, and so does the list, or every Save
        // would leave it alone for replacing what its row did not say.
        {
            MetadataStore metadata(root / "no-length" / "metadata.db");
            const Track known = track("Zwielicht", 3, "", 1000.0);
            Track copy = track("Zwielicht", 3, "Mai", 1000.0);
            copy.filename = "Zwielicht-2.mp3";
            copy.filePath = "/media/RV2/Contents/Copies/Zwielicht-2.mp3";
            copy.durationSeconds = 0.0;
            MetadataSource source = from(StickA, CatalogOld);
            store(metadata, {known, copy}, source);
            copy.comment = "Juni";
            source = from(StickA, CatalogNew);
            source.wholeStick = {known, copy};
            const auto planned = [&] {
                std::vector<std::string> rows;
                for (const std::int64_t id : metadata.rowIdsFor(source.wholeStick, source)) {
                    rows.push_back(std::to_string(id));
                }
                assert(rows.size() == 2 && rows[0] != rows[1]);
                return seabass::domain::planMetadataBackup(source.wholeStick, metadata.readAll(), CatalogNew,
                                                           metadata.knownOriginsFor(StickA), rows);
            };
            const auto plan = planned();
            assert(plan.proposals.size() == 1 && !plan.proposals[0].isNew);
            assert(plan.proposals[0].replaced.comment == "Mai" && !plan.proposals[0].replaced.conflict);
            source.replacesAsShown = {plan.proposals[0].replaced};
            assert(store(metadata, {copy}, source).leftAlone.empty());
            assert(planned().proposals.empty() && "and the list settles");
        }
        std::cout << "case 46 (a track that would replace more than its row said is left) OK\n";

        // ---- case 47: whose the playlists of a row are (#460) ---------------
        {
            MetadataStore metadata(root / "playlists-from" / "metadata.db");
            Track listed = track("Eins", 3, "", 1000.0);
            listed.playlists = {{"Warmup", 1}, {"Festival", 1}};
            store(metadata, {listed}, from(StickA, CatalogOld));
            listed.playlists = {{"Warmup", 1}};
            const auto playlists = [&](const std::string &id) {
                const auto plan = seabass::domain::planMetadataBackup({listed}, metadata.readAll(), CatalogMid, metadata.knownOriginsFor(id));
                assert(plan.proposals.size() == 1 && plan.proposals[0].playlistsOffered);
                assert(!plan.proposals[0].replaced.conflict);
                return plan.proposals[0].replaced.playlists;
            };
            assert(!playlists(StickA) && playlists(StickB) && playlists(""));
        }
        std::cout << "case 47 (another stick's playlists are told) OK\n";
    }

    // ---- case 48: the genre backed up, in a store 1.0 shares (#368) --------
    {
        const fs::path genreDb = root / "genres" / "metadata.db";
        const std::string StickA = "5D0A-11F2";
        const std::string StickB = "7C1E-90AB";
        const auto from = [&](const std::string &id, std::int64_t at) {
            MetadataSource source = sourceFor(stick, "RV2", at);
            source.strongId = id;
            source.libraryId = id;
            return source;
        };
        const auto track = [&](const std::string &title, const std::string &genre) {
            Track one = sampleTrack(stick, "Contents/Kalte Nacht/" + title + ".mp3", title);
            one.genre = genre;
            one.rating = 3;
            one.cues = {hotCue(1, 2500.0)};
            return one;
        };
        const auto rowOf = [](MetadataStore &metadata, const std::string &title) {
            const auto rows = metadata.readAll();
            const auto found = std::find_if(rows.begin(), rows.end(), [&](const Track &row) { return row.title == title; });
            assert(found != rows.end());
            return *found;
        };
        // A store as 1.0 leaves it: none of the tables added since, a track in it.
        {
            MetadataStore metadata(genreDb);
            store(metadata, {track("Alt", "")}, from(StickA, CatalogOld));
        }
        rawExec(genreDb, "DROP TABLE genres; DROP TABLE field_dates; DROP TABLE field_sources; DROP TABLE engine_cues;");
        {
            MetadataStore metadata(genreDb);
            assert(rawText(genreDb, "SELECT version FROM schema_version") == "4" && "no version a 1.0 would move aside");
            assert(rawText(genreDb, "SELECT count(*) FROM sqlite_master WHERE name = 'genres'") == "1" && "it gains the table");
            const Track old = rowOf(metadata, "Alt");
            assert(old.cues.size() == 1 && old.rating == 3);
            assert(old.genreUnread && old.genre.empty() && "no genre was backed up: not known, not none");

            // Backed up as none is told apart from not backed up.
            store(metadata, {track("Ohne", "")}, from(StickA, CatalogOld));
            assert(!rowOf(metadata, "Ohne").genreUnread && rowOf(metadata, "Ohne").genre.empty());
            Track unread = track("Ungelesen", "");
            unread.genreUnread = true;
            store(metadata, {unread}, from(StickA, CatalogOld));
            assert(rowOf(metadata, "Ungelesen").genreUnread && "a genre that could not be read is not backed up as none");
            // Engine's own goes before the folded one.
            Track both = track("Beide", "House");
            both.catalogRows = {{.format = "rekordbox", .genre = "House"}, {.format = "engine", .genre = "Techno"}};
            store(metadata, {both}, from(StickA, CatalogOld));
            assert(rowOf(metadata, "Beide").genre == "Techno");

            // The old track gets one; a stick with none never erases it, nor
            // does another spelling of it change it.
            store(metadata, {track("Alt", "House")}, from(StickA, CatalogMid));
            assert(rowOf(metadata, "Alt").genre == "House" && !rowOf(metadata, "Alt").genreUnread);
            store(metadata, {track("Alt", "")}, from(StickA, CatalogNew));
            assert(rowOf(metadata, "Alt").genre == "House" && "none never erases a genre");
            const std::string authored = rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Alt'");
            const auto summary = store(metadata, {track("Alt", " house ")}, from(StickA, CatalogNew));
            assert(summary.tracksUnchanged == 1 && rowOf(metadata, "Alt").genre == "House" && "the stored spelling stays");
            assert(rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Alt'") == authored);
            // An older stick's other genre does not win; a newer one's does.
            store(metadata, {track("Alt", "Trance")}, from(StickB, CatalogOld));
            assert(rowOf(metadata, "Alt").genre == "House");
        }

        // A genre-only change dates the genre alone, and says whose it is. The
        // row's authored_at stays: 1.0 dates the cues, rating, comment and
        // play count by it, and a genre backed up would have it take cues
        // from 2023 for new.
        {
            MetadataStore metadata(genreDb);
            store(metadata, {track("Datum", "House")}, from(StickA, CatalogOld));
            const std::string authored = rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Datum'");
            store(metadata, {track("Datum", "Techno")}, from(StickB, CatalogNew));
            Track row = rowOf(metadata, "Datum");
            assert(row.genre == "Techno" && row.metadataModifiedAt == CatalogOld && "the row's date stays");
            assert(rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Datum'") == authored);
            assert(row.datesOfFields().genre == CatalogNew && row.datesOfFields().rating == CatalogOld
                   && row.datesOfFields().cues == CatalogOld);
            const auto origins = metadata.valueOriginsBySourceId().at(row.sourceId);
            assert(origins.genre == StickB && origins.rating == StickA);
            // Another value moving later keeps the genre's date and stick.
            Track rated = track("Datum", "Techno");
            rated.rating = 5;
            store(metadata, {rated}, from(StickA, CatalogNewest));
            row = rowOf(metadata, "Datum");
            assert(row.rating == 5 && row.datesOfFields().rating == CatalogNewest && row.datesOfFields().genre == CatalogNew);
            assert(metadata.valueOriginsBySourceId().at(row.sourceId).genre == StickB);
        }
        // A genre the row did not say would go is not replaced (#460).
        {
            MetadataStore metadata(genreDb);
            store(metadata, {track("Gezeigt", "House")}, from(StickB, CatalogOld));
            MetadataSource source = from(StickA, CatalogNew);
            source.replacesAsShown = {seabass::domain::ReplacedValues{}};
            assert(store(metadata, {track("Gezeigt", "Techno")}, source).leftAlone.size() == 1);
            assert(rowOf(metadata, "Gezeigt").genre == "House");
            const auto plan = seabass::domain::planMetadataBackup({track("Gezeigt", "Techno")}, metadata.readAll(), CatalogNew,
                                                                  metadata.knownOriginsFor(StickA), {},
                                                                  [](std::string_view a, std::string_view b) { return a == b; });
            assert(plan.proposals.size() == 1 && plan.proposals[0].replaced.genre == "House" && plan.proposals[0].replaced.conflict);
            source.replacesAsShown = {plan.proposals[0].replaced};
            assert(store(metadata, {track("Gezeigt", "Techno")}, source).leftAlone.empty());
            assert(rowOf(metadata, "Gezeigt").genre == "Techno");
        }
        // 1.0 writes the row (it moves authored_at, and knows no genre): the
        // genre stays with its own date and stick.
        rawExec(genreDb, "UPDATE tracks SET rating = 1, authored_at = '2026-10-10T00:00:00Z' WHERE title = 'Datum'");
        {
            MetadataStore metadata(genreDb);
            const Track row = rowOf(metadata, "Datum");
            assert(row.genre == "Techno" && row.datesOfFields().genre == CatalogNew
                   && row.datesOfFields().rating == row.metadataModifiedAt);
            assert(metadata.valueOriginsBySourceId()[row.sourceId].genre == StickB);
            // A stick whose genre is newer than the genre, though older than
            // what 1.0 wrote, has its genre offered and taken; the row's date
            // stays 1.0's.
            Track later = track("Datum", "Trance");
            later.rating = 1;
            const auto plan = seabass::domain::planMetadataBackup({later}, metadata.readAll(), CatalogNewest,
                                                                  metadata.knownOriginsFor(StickA));
            assert(plan.proposals.size() == 1 && plan.proposals[0].genreOffered && "the genre's own date decides");
            const std::string authored = rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Datum'");
            store(metadata, {later}, from(StickA, CatalogNewest));
            assert(rowOf(metadata, "Datum").genre == "Trance" && rowOf(metadata, "Datum").datesOfFields().genre == CatalogNewest);
            assert(rawText(genreDb, "SELECT authored_at FROM tracks WHERE title = 'Datum'") == authored);
        }
        {
            MetadataStore metadata(genreDb);
            const Track row = rowOf(metadata, "Datum");
            // A track removed takes its genre along, as one 1.0 deletes does.
            const std::string before = rawText(genreDb, "SELECT count(*) FROM genres");
            assert(metadata.removeTracks({std::stoll(row.sourceId)}) == 1);
            assert(std::stoi(rawText(genreDb, "SELECT count(*) FROM genres")) == std::stoi(before) - 1);
            assert(rawText(genreDb, "SELECT count(*) FROM genres WHERE track_id NOT IN (SELECT id FROM tracks)") == "0");
        }
        std::cout << "case 48 (the genre backed up, in a store 1.0 shares) OK\n";
    }

    // ---- case 49: a stick whose date says nothing (#658) ----------------
    {
        const fs::path unknownDb = root / "unknown-date" / "metadata.db";
        MetadataStore metadata(unknownDb);
        const auto track = [&](const std::string &comment) {
            Track one = sampleTrack(stick, "Contents/Kalte Nacht/Abend.mp3", "Abend");
            one.comment = comment;
            return one;
        };
        const auto row = [&] { return metadata.readAll().at(0); };
        constexpr std::int64_t NewYear2017 = 1'483'243'200;
        store(metadata, {track("before")}, sourceFor(stick, "RV2", CatalogMid));

        // Backed up after an evening on a player without a clock, as the page
        // does it: planned, shown, ticked.
        const auto take = [&](const Track &one, std::int64_t at) {
            const auto plan = seabass::domain::planMetadataBackup({one}, metadata.readAll(), at, metadata.knownOriginsFor("A"));
            assert(plan.proposals.size() == 1 && plan.proposals[0].replaced.orderUnknown);
            auto source = sourceFor(stick, "RV2", at);
            source.strongId = "A";
            // Unseen, the store keeps what it has.
            const std::string had = row().comment;
            store(metadata, {one}, source);
            assert(row().comment == had);
            source.replacesAsShown = {seabass::domain::ReplacedValues{}};
            assert(store(metadata, {one}, source).leftAlone.size() == 1 && row().comment == had && "nor what the row did not say");
            source.replacesAsShown = {plan.proposals[0].replaced};
            assert(store(metadata, {one}, source).leftAlone.empty() && row().comment == one.comment);
        };
        take(track("in the club"), 0);
        // Its own date is not known, and 1.0 takes it for old, as it did 2017.
        assert(row().datesOfFields().comment == 0 && row().metadataModifiedAt == CatalogMid);
        assert(rawText(unknownDb, "SELECT comment_at FROM field_dates") == "0");
        assert(rawText(unknownDb, "SELECT version FROM schema_version") == "4");
        // A later stick does not go over it unasked.
        take(track("at home"), CatalogNew);
        assert(row().datesOfFields().comment == CatalogNew);

        // As an older Seabass stored it, dated 2017 as a whole.
        rawExec(unknownDb, "DELETE FROM field_dates; UPDATE tracks SET authored_at = '2017-01-01T04:00:00Z'");
        assert(row().datesOfFields().comment == 0 && row().metadataModifiedAt == 0);
        take(track("another evening"), NewYear2017);
        assert(rawText(unknownDb, "SELECT authored_at FROM tracks") == "1970-01-01T00:00:00Z");
        std::cout << "case 49 (a stick whose date says nothing replaces nothing unasked) OK\n";
    }

    // ---- case 50: a cue saved to the analysis files alone (#658) --------
    {
        using seabass::infrastructure::local::cuesMayBeLaterThan;
        namespace files = seabass::infrastructure;
        const fs::path club = root / "player-cues" / "stick";
        const fs::path folder = club / "PIONEER" / "USBANLZ" / "P001" / "00000001";
        fs::create_directories(folder);
        const std::string named = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        const fs::path dat = folder / "ANLZ0000.DAT";
        const fs::path ext = folder / "ANLZ0000.EXT";
        const auto written = [](const fs::path &file, std::int64_t at) {
            std::ofstream(file, std::ios::binary) << "analysis";
            files::setLastWriteTime(file, files::stick_backup::fromUnixSeconds(at));
        };
        const auto mayBeLater = [&](const std::string &file) { return cuesMayBeLaterThan(CatalogMid, club / "PIONEER", file); };
        constexpr std::int64_t NewYear2017 = 1'483'243'200;
        const std::int64_t nextWeek =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 7 * 86'400;
        assert(!mayBeLater(named) && "no file to look at");
        assert(!mayBeLater("") && !mayBeLater("/PIONEER/USBANLZ/P001/00000001/ANLZ0000.XYZ"));
        written(dat, CatalogOld);
        assert(!mayBeLater(named) && "no .EXT, and an old .DAT");
        written(ext, CatalogMid + 2);
        assert(!mayBeLater(named) && "written with the library, on FAT");
        for (const fs::path &file : {dat, ext}) {
            for (const std::int64_t at : {CatalogMid + 60, NewYear2017, nextWeek}) {
                written(file, at);
                assert(mayBeLater(named));
            }
            written(file, CatalogOld);
            assert(!mayBeLater(named));
        }
        // A file where the folder should be.
        std::ofstream(club / "PIONEER" / "USBANLZ" / "P002") << "in the way";
        assert(!mayBeLater("/PIONEER/USBANLZ/P002/00000001/ANLZ0000.DAT"));

        MetadataStore metadata(root / "player-cues" / "metadata.db");
        const auto track = [&](double positionMs, int rating) {
            Track one = sampleTrack(club, "Contents/Kalte Nacht/Nacht.mp3", "Nacht");
            one.cues = {hotCue(1, positionMs)};
            one.rating = rating;
            one.analysisFile = named;
            return one;
        };
        const auto cueAt = [&] { return metadata.readAll().at(0).cues.at(0).positionMs; };
        auto second = sourceFor(club, "SECOND", CatalogNew);
        second.strongId = "B";
        store(metadata, {track(32'000.0, 3)}, second);

        // Looked at only where the cues differ.
        int looks = 0;
        files::fileTimeHooksForTesting().time = [&](const fs::path &file, fs::file_time_type real) {
            looks += file.extension() == ".DAT" || file.extension() == ".EXT" ? 1 : 0;
            return real;
        };
        const auto planned = [&](const Track &one) {
            looks = 0;
            return seabass::domain::planMetadataBackup({one}, metadata.readAll(), CatalogMid, metadata.knownOriginsFor("A"), {}, {},
                                                       mayBeLater);
        };
        auto first = sourceFor(club, "FIRST", CatalogMid);
        first.strongId = "A";
        const auto stored = [&](const Track &one, std::vector<seabass::domain::ReplacedValues> shown) {
            looks = 0;
            auto source = first;
            source.replacesAsShown = std::move(shown);
            return store(metadata, {one}, source);
        };
        const Track same = track(32'000.0, 4);
        const Track moved = track(48'000.0, 4);
        assert(planned(same).proposals.empty() && looks == 0);
        assert(stored(same, {{}}).leftAlone.empty() && looks == 0 && "nor by the store");
        // No sign of a player: the backup is newer, for the plan and the store.
        assert(planned(moved).proposals.empty() && looks == 2);
        assert(stored(moved, {{}}).leftAlone.empty() && looks == 2 && cueAt() == 32'000.0);

        // The player's evening: asked, and taken once it is agreed to.
        written(ext, CatalogMid + 60);
        const auto plan = planned(moved);
        assert(plan.proposals.size() == 1 && plan.proposals[0].cuesOffered && !plan.proposals[0].ratingOffered);
        assert(plan.proposals[0].replaced.orderUnknown && plan.proposals[0].replaced.conflict);
        stored(moved, {});
        assert(looks == 0 && cueAt() == 32'000.0 && "shown to nobody, the store keeps its own");
        assert(stored(moved, {{}}).leftAlone.size() == 1 && cueAt() == 32'000.0 && "nor what the row did not say");
        assert(stored(moved, {plan.proposals[0].replaced}).leftAlone.empty() && cueAt() == 48'000.0);
        const Track row = metadata.readAll().at(0);
        assert(row.rating == 3 && "the rating goes by the library");
        assert(row.datesOfFields().cues == 0 && row.datesOfFields().rating == CatalogNew && "and nobody knows when it was set");
        assert(planned(moved).proposals.empty() && "not listed again");
        files::fileTimeHooksForTesting().time = {};
        std::cout << "case 50 (cues that may be newer than their library are asked about) OK\n";
    }

    // ---- case 51: two files on one stick that are one recording ---------
    // The same file name and length under other tags, as in rekordbox and in
    // Engine. What they differ in is no question of which is newer (#658).
    {
        const auto copy = [&](const std::string &folder, const std::string &title, int rating, std::vector<CuePoint> cues) {
            Track one = sampleTrack(stick, "Contents/" + folder + "/zweimal.mp3", title);
            one.rating = rating;
            one.cues = std::move(cues);
            one.playlists = {{folder, 1}};
            return one;
        };
        struct Ran
        {
            seabass::domain::MetadataBackupPlan plan;
            seabass::infrastructure::local::MetadataBackupSummary summary;
        };
        // As the page does it: planned, all of it ticked, stored.
        const auto backUp = [&](MetadataStore &metadata, const std::vector<Track> &tracks, std::int64_t at, const std::string &id) {
            auto source = sourceFor(stick, "RV2", at);
            source.strongId = id;
            source.wholeStick = tracks;
            std::vector<std::string> rows;
            for (const std::int64_t row : metadata.rowIdsFor(tracks, source)) {
                rows.push_back(row == 0 ? std::string() : std::to_string(row));
            }
            Ran ran;
            ran.plan = seabass::domain::planMetadataBackup(tracks, metadata.readAll(), at, metadata.knownOriginsFor(id), rows);
            std::vector<Track> ticked;
            for (const auto &proposal : ran.plan.proposals) {
                ticked.push_back(proposal.stickTrack);
                source.replacesAsShown.push_back(proposal.replaced);
            }
            ran.summary = store(metadata, ticked, source);
            return ran;
        };

        // Both new: the first one's rating stays, the second's cue comes in.
        MetadataStore metadata(root / "copies" / "metadata.db");
        const Track first = copy("Eins", "Zweimal", 4, {hotCue(1, 1000.0)});
        Track second = copy("Zwei", "Doppelt", 2, {hotCue(1, 1000.0), hotCue(2, 9000.0)});
        Ran ran = backUp(metadata, {first, second}, CatalogMid, "A");
        assert(ran.plan.proposals.size() == 2 && metadata.trackCount() == 1 && "precondition: two new files, one row");
        assert(ran.summary.leftAlone.empty() && "nothing changed since the list was read");
        assert(metadata.readAll().at(0).rating == 4 && metadata.readAll().at(0).cues.size() == 2);

        // Again, with nothing changed: nothing to back up, nothing asked.
        ran = backUp(metadata, {first, second}, CatalogMid, "A");
        assert(ran.plan.proposals.empty() && ran.summary.leftAlone.empty());

        // Something else of the second is new: taken, and the rating stays.
        second.playCount = 7;
        ran = backUp(metadata, {first, second}, CatalogMid, "A");
        assert(ran.plan.proposals.size() == 1 && ran.plan.proposals[0].playCountOffered && !ran.plan.proposals[0].ratingOffered
               && !ran.plan.proposals[0].replaced.orderUnknown);
        assert(ran.summary.leftAlone.empty() && metadata.readAll().at(0).rating == 4 && metadata.readAll().at(0).playCount == 7);

        // Rated anew on a stick of a later date: taken, unasked.
        MetadataStore later(root / "copies-later" / "metadata.db");
        Track rated = copy("Eins", "Zweimal", 4, {hotCue(1, 1000.0)});
        const Track beside = copy("Zwei", "Doppelt", 2, {hotCue(1, 1000.0)});
        backUp(later, {rated, beside}, CatalogMid, "A");
        rated.rating = 5;
        ran = backUp(later, {rated, beside}, CatalogNew, "A");
        assert(ran.plan.proposals.size() == 1 && !ran.plan.proposals[0].replaced.conflict && ran.summary.leftAlone.empty());
        assert(later.readAll().at(0).rating == 5);

        // Another stick of the same date is still a question, and what its
        // row did not say is still left alone.
        const Track theirs = copy("Eins", "Zweimal", 1, {hotCue(1, 1000.0)});
        auto unsaid = sourceFor(stick, "OTHER", CatalogNew);
        unsaid.strongId = "B";
        unsaid.replacesAsShown = {seabass::domain::ReplacedValues{}};
        assert(store(later, {theirs}, unsaid).leftAlone.size() == 1 && later.readAll().at(0).rating == 5);
        ran = backUp(later, {theirs}, CatalogNew, "B");
        assert(ran.plan.proposals.size() == 1 && ran.plan.proposals[0].ratingOffered && ran.plan.proposals[0].replaced.orderUnknown);
        assert(ran.summary.leftAlone.empty() && later.readAll().at(0).rating == 1 && "agreed to");

        // Each value for itself: the rating is among the copies, the moved
        // cue is in neither as the backup has it, so it is asked about and,
        // agreed to, taken.
        MetadataStore each(root / "copies-each" / "metadata.db");
        backUp(each, {copy("Eins", "Zweimal", 4, {hotCue(1, 1000.0)})}, CatalogMid, "C");
        const Track differs = copy("Zwei", "Doppelt", 2, {hotCue(1, 5000.0)});
        const Track agrees = copy("Eins", "Zweimal", 4, {hotCue(1, 5000.0)});
        ran = backUp(each, {differs, agrees}, CatalogMid, "A");
        assert(ran.plan.proposals.size() == 1 && ran.plan.proposals[0].stickTrack.title == "Doppelt");
        assert(ran.plan.proposals[0].cuesOffered && ran.plan.proposals[0].replaced.orderUnknown
               && !ran.plan.proposals[0].ratingOffered);
        assert(ran.summary.leftAlone.empty() && each.trackCount() == 1);
        assert(each.readAll().at(0).cues.at(0).positionMs == 5000.0 && each.readAll().at(0).rating == 4);
        assert(backUp(each, {differs, agrees}, CatalogMid, "A").plan.proposals.empty() && "asked once");

        // A copy with nothing to offer takes no question off the list.
        MetadataStore asked(root / "copies-asked" / "metadata.db");
        backUp(asked, {copy("Eins", "Zweimal", 4, {hotCue(1, 1000.0)})}, CatalogMid, "C");
        Track nothingNew = copy("Zwei", "Zweimal", 2, {});
        nothingNew.playlists = agrees.playlists;
        ran = backUp(asked, {nothingNew, agrees}, CatalogMid, "A");
        assert(ran.plan.alreadyCurrent == 1 && ran.plan.proposals.size() == 1 && ran.plan.proposals[0].cuesOffered
               && ran.plan.proposals[0].replaced.orderUnknown);
        assert(ran.summary.leftAlone.empty() && asked.readAll().at(0).cues.at(0).positionMs == 5000.0);
        assert(backUp(asked, {nothingNew, agrees}, CatalogMid, "A").plan.proposals.empty() && "asked once");
        std::cout << "case 51 (copies on one stick that differ are not asked about) OK\n";
    }

    return 0;
}
