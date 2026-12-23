// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Sync Cue Points' scan on its one bar (#58), each stretch weighed by
// what a unit of it costs (SyncController::scanWeights()), through
// SyncController the way the page sees it: scanLabel, scanCurrent and
// scanTotal. On copies of tests/fixtures/anonymized_library (never the
// fixture itself), with the analysis switches on so every stretch of the
// scan runs:
//
//   full       all three catalogs. Each catalog stretch takes the span
//              its plan holds for it, from the same plan and read made
//              apart from the page; the comparisons and the analysis
//              check after them a multiple of their weight.
//   playlist   the scan scoped to a small playlist by a fresh page after
//              a scan of the whole library, the catalogs to be read
//              again: the passes after the reads planned at the
//              playlist's size, and no step of the bar more than 2% of it.
//   stale      the same, but a catalog rewritten keeping its modification
//              time (only its size changed): the remembered size is not
//              trusted, the passes are planned for the whole library.
//   wal        the same, but a commit left in m.db's -wal alone, the
//              database file as it was to the byte and the time (a
//              stick pulled from a player, #422): the remembered size
//              is not trusted.
//   during     the same, but export.pdb rewritten while the scan before
//              read it: that scan's counts are of the catalog before the
//              write, so the next one does not trust them.
//   partial    the same, but the catalog cache holding only one of the
//              catalogs the scan compares: the held count does not pace
//              the bar, the remembered size does.
//   empty      all three catalogs with no track: every stretch is
//              announced with nothing to count and costs 1, the plan
//              included.
//   rekordbox  the rekordbox tree alone (DeviceLibrary and OneLibrary).
//   engine     the Engine library alone.
//   noanalysis both catalogs with the analysis switches off: the cue
//              offset search (#121) still runs after the last counted
//              stretch, and has a stretch of its own (#163), the last
//              of the scan.
//
// In every case the total is announced once and never changes, the bar
// never goes back, every stretch begins before the total (a plan short of
// the work would pile its last stretches at the end), the bar ends
// exactly at its total, and it gets there on the last stretch's own
// steps: no stretch leaves part of its share for a jump at the end.
//
// With SEABASS_SYNC_SCAN_TIMES set it prints each stretch's seconds, and
// argv[1] may be a copy laid out like the fixture with a Contents folder
// of audio: how SyncController::scanWeights() is measured again.
//
// argv[1]: tests/fixtures/anonymized_library; argv[2]: the case.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "application/phased_progress.hpp"
#include "application/sync_analysis_policy.hpp"
#include "domain/track_scope.hpp"
#include "empty_library_fixture.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/sync_controller.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wal_left_behind.hpp"

#include <sqlite3.h>

namespace fs = std::filesystem;
using seabass::application::StretchWeights;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::SyncController;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

// A stretch as the page saw it: its label and how far the bar moved
// while the label stood.
struct Stretch
{
    std::string label;
    size_t start = 0;
    size_t units = 0;
    std::vector<size_t> positions;  // where the bar stood at each step of it
    double seconds = 0;
};

struct Scan
{
    std::vector<Stretch> stretches;
    std::vector<int> totals;  // every non-zero total the page was shown
    bool forwardOnly = true;
    int last = 0;
    int total = 0;
    double seconds = 0;  // from the bar's announcement to the end
    size_t largestStep = 0;  // the most the bar moved at once, anywhere in the scan
    QVariantMap playlistTrackCounts;
};

// Runs the page's scan and records it. The stretch a label names starts
// where the bar stood when the label came: PhasedProgress moves the bar
// to the end of a stretch before it names the next.
Scan scan(SyncController &controller, const QString &pioneer, const QString &engine,
          const QString &playlist = QString())
{
    Scan out;
    QString label = controller.scanLabel();  // what the scan before left standing
    QElapsedTimer clock;
    clock.start();
    double stretchBegan = 0;
    const QMetaObject::Connection recording = QObject::connect(&controller, &SyncController::scanProgressChanged, [&] {
        const int current = controller.scanCurrent();
        if (controller.scanTotal() > 0) {
            out.totals.push_back(controller.scanTotal());
        }
        if (current < out.last) {
            out.forwardOnly = false;
        }
        out.last = std::max(out.last, current);
        if (controller.scanLabel() != label) {
            const double now = clock.nsecsElapsed() / 1e9;
            if (!out.stretches.empty()) {
                out.stretches.back().seconds = now - stretchBegan;
            }
            stretchBegan = now;
            label = controller.scanLabel();
            out.stretches.push_back({label.toStdString(), static_cast<size_t>(current), 0, {}, 0});
        }
        if (!out.stretches.empty() && (out.stretches.back().positions.empty()
                                       || out.stretches.back().positions.back() != static_cast<size_t>(current))) {
            out.stretches.back().positions.push_back(static_cast<size_t>(current));
        }
    });
    controller.analyze(pioneer, engine, playlist);
    QSignalSpy busy(&controller, &SyncController::busyChanged);
    for (int i = 0; i < 3000 && controller.busy(); ++i) {
        busy.wait(100);
    }
    assert(!controller.busy());
    QObject::disconnect(recording);  // the next scan of this controller records its own
    if (!controller.errorMessage().isEmpty()) {
        std::cerr << "scan: " << controller.errorMessage().toStdString() << "\n";
    }
    assert(controller.errorMessage().isEmpty());
    if (!out.stretches.empty()) {
        out.stretches.back().seconds = clock.nsecsElapsed() / 1e9 - stretchBegan;
    }
    // The bar's own label stands while the scan counts, before there is a
    // bar: its time is not the bar's.
    for (size_t i = 1; i < out.stretches.size(); ++i) {
        out.seconds += out.stretches[i].seconds;
    }
    out.playlistTrackCounts = controller.playlistTrackCounts();
    size_t previous = 0;
    for (const Stretch &stretch : out.stretches) {
        for (size_t position : stretch.positions) {
            out.largestStep = std::max(out.largestStep, position - std::min(previous, position));
            previous = position;
        }
    }
    out.total = out.totals.empty() ? 0 : out.totals.back();
    for (size_t i = 0; i < out.stretches.size(); ++i) {
        const size_t end = i + 1 < out.stretches.size() ? out.stretches[i + 1].start : static_cast<size_t>(out.last);
        out.stretches[i].units = end - out.stretches[i].start;
    }
    return out;
}

// With SEABASS_SYNC_SCAN_TIMES set, each stretch's seconds and its share
// of the bar against its share of the time: how the weights in
// SyncController::scanWeights() are measured again.
void print(const Scan &s)
{
    std::cout << "  total " << s.total << ":";
    for (const Stretch &stretch : s.stretches) {
        std::cout << " [" << stretch.label << " " << stretch.units << "]";
    }
    std::cout << "\n";
    if (qEnvironmentVariableIsEmpty("SEABASS_SYNC_SCAN_TIMES")) {
        return;
    }
    std::printf("  %-36s %8s %7s %9s %7s\n", "stretch", "units", "bar", "seconds", "time");
    for (size_t i = 1; i < s.stretches.size(); ++i) {
        const Stretch &stretch = s.stretches[i];
        std::printf("  %-36s %8zu %6.1f%% %9.3f %6.1f%%\n", stretch.label.c_str(), stretch.units,
                    s.total ? 100.0 * stretch.units / s.total : 0.0, stretch.seconds,
                    s.seconds > 0 ? 100.0 * stretch.seconds / s.seconds : 0.0);
    }
    std::printf("  %-36s %8d %7s %9.3f\n", "whole bar", s.total, "", s.seconds);
}

// The rules every case keeps. The first "stretch" is the bar's own label,
// shown while the scan counts, which moves nothing.
Scan scan(const QString &pioneer, const QString &engine)
{
    SyncController controller;
    return scan(controller, pioneer, engine);
}

// `wantSteps`: the last stretch counts enough to take several steps, so the
// bound on its last one below says something.
void checkOneBar(const Scan &s, const std::string &name, bool wantSteps = true)
{
    check(s.total > 0, name + ": the bar is planned");
    bool constant = true;
    for (int t : s.totals) {
        constant = constant && t == s.total;
    }
    check(constant, name + ": the total is announced once and never changes");
    check(s.forwardOnly, name + ": the bar never goes back");
    check(s.last == s.total, name + ": the bar ends exactly at its total");
    for (size_t i = 1; i < s.stretches.size(); ++i) {
        check(s.stretches[i].start < static_cast<size_t>(s.total),
              name + ": \"" + s.stretches[i].label + "\" begins before the end (the plan covers it)");
        check(s.stretches[i].units > 0, name + ": \"" + s.stretches[i].label + "\" moves the bar");
    }
    // No jump at the end: every stretch filled its own planned share with
    // its own ticks, so the last step onto the total is one of the last
    // stretch's steps, not what the plan had left over (one unit for the
    // integer rounding). A last stretch of one step has nothing to compare.
    if (s.stretches.size() > 1) {
        const std::vector<size_t> &steps = s.stretches.back().positions;
        size_t largest = 0;
        for (size_t i = 1; i + 1 < steps.size(); ++i) {
            largest = std::max(largest, steps[i] - steps[i - 1]);
        }
        const size_t lastStep = steps.size() >= 2 ? steps.back() - steps[steps.size() - 2] : 0;
        check(!wantSteps || steps.size() >= 3,
              name + ": the last stretch takes several steps (" + std::to_string(steps.size()) + " positions)");
        check(steps.size() < 3 || lastStep <= largest + 1,
              name + ": the bar reaches its total on the last stretch's own step (" + std::to_string(lastStep)
                  + " onto the end, its steps at most " + std::to_string(largest) + ")");
    }
}

// The stretches one catalog's read announces, each with the span its plan
// holds for it: what the page's bar has to show for it, whatever the
// stretch counted. Planned and read apart from the page, through a cache
// of its own.
std::vector<Stretch> plannedRead(const std::string &format, const std::string &path, const StretchWeights &weights)
{
    struct Record : seabass::application::ProgressReporter
    {
        seabass::application::BarPlan plan;
        std::vector<Stretch> stretches;
        void start(const std::string &label, size_t) override
        {
            stretches.push_back({label, 0, plan.take(label).value_or(0), {}, 0});
        }
        void tick(size_t) override {}
        void finish() override {}
        void warn(const std::string &) override {}
    } record;
    record.plan = seabass::application::BarPlan(weights);
    LibraryCatalogCache cache(LibraryCatalogCache::realStageForTesting(), LibraryCatalogCache::realMtimeForTesting());
    const auto planned = cache.plannedUnits(format, path, LibraryCatalogCache::Detail::Full,
                                            seabass::application::CancellationToken::none(), &record.plan);
    assert(planned.has_value());
    (void)planned;
    cache.tracksFor(format, path, LibraryCatalogCache::Detail::Full, record);
    return record.stretches;
}

void fullCase(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    // A fixture laid out like the committed one with the audio beside it,
    // for measuring the weights again (see SyncController::scanWeights()).
    if (fs::is_directory(fixture / "Contents")) {
        fs::copy(fixture / "Contents", stick / "Contents", fs::copy_options::recursive);
    }
    const std::string pioneer = seabass::pathToUtf8(stick / "PIONEER");
    const std::string engine = seabass::pathToUtf8(stick / "Engine Library");
    const StretchWeights &weights = SyncController::scanWeights();

    std::vector<Stretch> expected;
    for (const auto &[format, path] :
         {std::pair<std::string, std::string>{"rekordbox", pioneer}, {"engine", engine}, {"onelibrary", pioneer}}) {
        for (Stretch &stretch : plannedRead(format, path, weights)) {
            expected.push_back(std::move(stretch));
        }
    }
    const Scan s = scan(seabass::gui::pathToQString(stick / "PIONEER"), seabass::gui::pathToQString(stick / "Engine Library"));
    print(s);
    checkOneBar(s, "full");
    // The bar's label, the catalogs' stretches, the two comparisons (one
    // label, so one stretch here), the cue offset search, the analysis
    // check.
    check(s.stretches.size() == 1 + expected.size() + 3, "full: every stretch of the scan is on the bar");
    for (size_t i = 0; i < expected.size() && i + 1 < s.stretches.size(); ++i) {
        const Stretch &seen = s.stretches[i + 1];
        check(seen.label == expected[i].label && seen.units == expected[i].units,
              "full: \"" + expected[i].label + "\" takes " + std::to_string(expected[i].units)
                  + " units, its planned span (seen \"" + seen.label + "\" " + std::to_string(seen.units) + ")");
    }
    // The weights are what makes these differ from the counts: the
    // heaviest catalog pass per unit, rekordbox's cue read, weighs more
    // than a unit a track.
    check(weights.weightOf("Reading rekordbox cues") > weights.weightOf("Checking files"),
          "full: a cue read weighs more than a file check");
    if (s.stretches.size() == 1 + expected.size() + 3) {
        const Stretch &comparing = s.stretches[s.stretches.size() - 3];
        const Stretch &offsets = s.stretches[s.stretches.size() - 2];
        check(comparing.label == "Comparing cues" && comparing.units % weights.weightOf("Comparing cues") == 0,
              "full: the comparisons take a multiple of their weight");
        check(offsets.label == "Checking cue offsets" && offsets.units % weights.weightOf("Checking cue offsets") == 0,
              "full: the cue offset search takes a multiple of its weight");
        check(s.stretches.back().label == "Checking beat grids and waveforms", "full: the analysis check comes last");
    }
}

// Scoped to a small playlist on a library whose catalogs are still to be
// read, by a page opened afresh on a remembered playlist: the playlist's
// size is known from the scan before (any page's), so the comparisons and
// the analysis check are planned at its size, not the library's. Planned for the
// library, a playlist's handful filled a third of the bar in a few big
// steps at the end. No step of the bar anywhere is more than 2% of it.
void playlistCase(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
    const QString engine = seabass::gui::pathToQString(stick / "Engine Library");
    // A page scans the whole library first, and is closed.
    const Scan whole = scan(pioneer, engine);
    QString small;
    int smallest = 0;
    for (auto it = whole.playlistTrackCounts.cbegin(); it != whole.playlistTrackCounts.cend(); ++it) {
        const int count = it.value().toInt();
        if (count >= 3 && (smallest == 0 || count < smallest)) {
            small = it.key();
            smallest = count;
        }
    }
    check(!small.isEmpty(), "playlist: the fixture has a playlist of a few tracks");
    if (small.isEmpty()) {
        return;
    }
    // Every catalog to be read again.
    auto &cache = LibraryCatalogCache::instance();
    cache.invalidate("rekordbox", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("onelibrary", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("engine", seabass::pathToUtf8(stick / "Engine Library"));
    std::cout << "  scoped to a playlist of " << smallest << " tracks, the catalogs still to read\n";
    // A page opened afresh on the remembered playlist: its controller has
    // never scanned, so the playlist's size is what the scan before left
    // for this library, the catalogs as they were.
    SyncController fresh;
    const Scan scoped = scan(fresh, pioneer, engine, small);
    print(scoped);
    // The playlist's few tracks give the analysis check a step or two:
    // the bound on the largest step below is the one that says something.
    checkOneBar(scoped, "playlist", false);
    check(scoped.stretches.size() > 3 && scoped.stretches[1].label == "Scanning rekordbox tracks",
          "playlist: the catalogs are read again");
    const StretchWeights &weights = SyncController::scanWeights();
    const size_t n = static_cast<size_t>(smallest);
    if (scoped.stretches.size() >= 4) {
        // The end of the bar, in the order the scan runs the stages: the
        // two comparisons, then the cue offset search (#163), then the
        // analysis check. Read from the end by the stage, not by a count
        // of stages: a stage added at the end moves every index.
        const Stretch &comparing = scoped.stretches[scoped.stretches.size() - 3];
        const Stretch &offsets = scoped.stretches[scoped.stretches.size() - 2];
        const Stretch &analysis = scoped.stretches.back();
        check(comparing.label == "Comparing cues" && comparing.units == 2 * weights.unitsOf("Comparing cues", n),
              "playlist: the two comparisons are planned at the playlist's " + std::to_string(n) + " tracks ("
                  + std::to_string(comparing.units) + " units)");
        check(offsets.label == "Checking cue offsets" && offsets.units == weights.unitsOf("Checking cue offsets", n),
              "playlist: the cue offset search is planned at the playlist's size ("
                  + std::to_string(offsets.units) + " units)");
        check(analysis.label == "Checking beat grids and waveforms"
                  && analysis.units == weights.unitsOf("Checking beat grids and waveforms", n),
              "playlist: the analysis check is planned at the playlist's size (" + std::to_string(analysis.units)
                  + " units)");
    }
    std::cout << "  largest step " << scoped.largestStep << " of " << scoped.total << "\n";
    check(scoped.largestStep * 50 <= static_cast<size_t>(scoped.total),
          "playlist: no step of the bar is more than 2% of it (largest " + std::to_string(scoped.largestStep) + " of "
              + std::to_string(scoped.total) + ")");
}

// The units the "Comparing cues" stretches of a scan took on its bar.
size_t comparingUnits(const Scan &s)
{
    size_t units = 0;
    for (const Stretch &stretch : s.stretches) {
        if (stretch.label == "Comparing cues") {
            units += stretch.units;
        }
    }
    return units;
}

// The smallest playlist of at least `minCount` tracks the scan's summary
// counts, with its count.
QPair<QString, int> smallestPlaylist(const QVariantMap &counts, int minCount)
{
    QString name;
    int smallest = 0;
    for (auto it = counts.cbegin(); it != counts.cend(); ++it) {
        const int count = it.value().toInt();
        if (count >= minCount && (smallest == 0 || count < smallest)) {
            name = it.key();
            smallest = count;
        }
    }
    return {name, smallest};
}

// A catalog rewritten keeping its modification time (FAT32 keeps it to
// two seconds), so that only its size tells the rewrite apart: the
// playlist size the scan before remembered is not trusted then, and the
// passes after the reads are planned for the whole library, not the
// stale count.
void staleCase(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
    const QString engine = seabass::gui::pathToQString(stick / "Engine Library");
    const Scan whole = scan(pioneer, engine);
    const size_t libraryComparing = comparingUnits(whole);
    const auto [small, smallest] = smallestPlaylist(whole.playlistTrackCounts, 3);
    check(!small.isEmpty(), "stale: the fixture has a playlist of a few tracks");
    if (small.isEmpty()) {
        return;
    }
    // export.pdb rewritten with one byte more and its modification time
    // put back: what a quick rewrite looks like on a FAT32 stick.
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    const fs::file_time_type modified = seabass::infrastructure::lastWriteTime(pdb);
    {
        std::ofstream extra(pdb, std::ios::binary | std::ios::app);
        extra << ' ';
    }
    seabass::infrastructure::setLastWriteTime(pdb, modified);
    assert(seabass::infrastructure::lastWriteTime(pdb) == modified && "the time is put back exactly");
    // Every catalog to be read again.
    auto &cache = LibraryCatalogCache::instance();
    cache.invalidate("rekordbox", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("onelibrary", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("engine", seabass::pathToUtf8(stick / "Engine Library"));
    std::cout << "  export.pdb rewritten keeping its time, scoped to a playlist of " << smallest << " tracks\n";
    // A page opened afresh on the remembered playlist: the catalogs are
    // not in the cache, so the playlist's size is what the scan before
    // left for this library, if its catalogs are as it read them.
    SyncController fresh;
    const Scan scoped = scan(fresh, pioneer, engine, small);
    print(scoped);
    checkOneBar(scoped, "stale", false);
    check(scoped.stretches.size() > 3 && scoped.stretches[1].label == "Scanning rekordbox tracks",
          "stale: the catalogs are read again");
    const size_t comparing = comparingUnits(scoped);
    check(comparing == libraryComparing,
          "stale: a rewritten catalog's old counts are not trusted, the comparisons are planned for the whole "
          "library (" + std::to_string(comparing) + " units, the scan before's " + std::to_string(libraryComparing)
              + ")");
}

// After the scan of the whole library, the fresh page's scan scoped to its
// smallest playlist of a few tracks, every catalog to be read again: are
// its comparisons planned for the whole library, the remembered size not
// trusted? `change` runs between the two scans.
template<typename Change>
void notTrustedCase(const std::string &name, const fs::path &fixture, const fs::path &stick, Change change,
                    const std::function<Scan(const QString &, const QString &)> &wholeScan = {})
{
    const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
    const QString engine = seabass::gui::pathToQString(stick / "Engine Library");
    const Scan whole = wholeScan ? wholeScan(pioneer, engine) : scan(pioneer, engine);
    const size_t libraryComparing = comparingUnits(whole);
    const auto [small, smallest] = smallestPlaylist(whole.playlistTrackCounts, 3);
    check(!small.isEmpty(), name + ": the fixture has a playlist of a few tracks");
    if (small.isEmpty()) {
        return;
    }
    change();
    auto &cache = LibraryCatalogCache::instance();
    cache.invalidate("rekordbox", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("onelibrary", seabass::pathToUtf8(stick / "PIONEER"));
    cache.invalidate("engine", seabass::pathToUtf8(stick / "Engine Library"));
    (void)fixture;
    SyncController fresh;
    const Scan scoped = scan(fresh, pioneer, engine, small);
    print(scoped);
    checkOneBar(scoped, name, false);
    const size_t comparing = comparingUnits(scoped);
    check(comparing == libraryComparing,
          name + ": the old counts are not trusted, the comparisons are planned for the whole library ("
              + std::to_string(comparing) + " units, the scan before's " + std::to_string(libraryComparing) + ")");
}

void copyLibrary(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
}

bool sql(sqlite3 *db, const char *statement)
{
    char *error = nullptr;
    const bool ok = sqlite3_exec(db, statement, nullptr, nullptr, &error) == SQLITE_OK;
    if (!ok) {
        std::cerr << "sql: " << (error ? error : "?") << " in " << statement << "\n";
    }
    sqlite3_free(error);
    return ok;
}

// A commit left in m.db's -wal alone (#422): a player stored something and
// the stick was pulled, the database file as it was to the byte and to the
// time. The scan before's stamp did not see a -wal; this one does.
void walCase(const fs::path &fixture, const fs::path &stick)
{
    copyLibrary(fixture, stick);
    const fs::path mdb = stick / "Engine Library" / "Database2" / "m.db";
    {
        sqlite3 *db = nullptr;
        const bool opened = sqlite3_open(seabass::pathToUtf8(mdb).c_str(), &db) == SQLITE_OK;
        check(opened && sql(db, "PRAGMA journal_mode=WAL;"), "wal: m.db is put in WAL mode, as Engine keeps it");
        sqlite3_close(db);
    }
    notTrustedCase("wal", fixture, stick, [&] {
        seabass::testing::WalLeftBehind left(mdb);
        sqlite3 *holder = nullptr;
        const bool opened = sqlite3_open(seabass::pathToUtf8(mdb).c_str(), &holder) == SQLITE_OK;
        check(opened
                  && sql(holder, "UPDATE Track SET rating = coalesce(rating, 0) + 1 "
                                 "WHERE id = (SELECT min(id) FROM Track);"),
              "wal: a player's commit");
        left.takeLog();
        sqlite3_close(holder);
        left.leaveAsPulled();
        check(left.databaseUnchanged(), "wal: m.db is as it was, the commit is in its -wal alone");
        std::cout << "  a commit left in m.db's -wal alone\n";
    });
}

// export.pdb rewritten while the scan before read it, after its rows were
// read: those counts are of the catalog before the write. A stamp taken
// after the read is of the catalog after it and would vouch for them.
void duringCase(const fs::path &fixture, const fs::path &stick)
{
    copyLibrary(fixture, stick);
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    const LibraryCatalogCache::StageFn real = LibraryCatalogCache::realStageForTesting();
    std::atomic<bool> written = false;
    LibraryCatalogCache writing(
        [&](LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
            std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
            seabass::application::ProgressReporter &progress, seabass::application::CancellationToken cancel) {
            real(stage, format, path, tracks, notes, progress, cancel);
            if (format == "rekordbox" && !written) {
                written = true;
                std::ofstream extra(pdb, std::ios::binary | std::ios::app);
                extra << ' ';
            }
        },
        LibraryCatalogCache::realMtimeForTesting());
    notTrustedCase(
        "during", fixture, stick, [&] { check(written, "during: export.pdb was written during the read"); },
        [&](const QString &pioneer, const QString &engine) {
            LibraryCatalogCache::setInstanceForTesting(&writing);
            const Scan whole = scan(pioneer, engine);
            LibraryCatalogCache::setInstanceForTesting(nullptr);
            return whole;
        });
}

// The catalog cache holds only the Engine catalog of the three the scan
// compares (Engine holds fewer of the playlist than the scan before
// counted, not one of them at all ideally): the held count does not pace
// the bar then, the playlist size the scan before remembered does.
void partialCase(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
    const QString engine = seabass::gui::pathToQString(stick / "Engine Library");
    const std::string pioneerUtf8 = seabass::pathToUtf8(stick / "PIONEER");
    const std::string engineUtf8 = seabass::pathToUtf8(stick / "Engine Library");
    const Scan whole = scan(pioneer, engine);
    // A playlist the summary counts higher than the Engine catalog holds.
    auto &cache = LibraryCatalogCache::instance();
    QString small;
    int smallest = 0;
    int engineHeld = 0;
    for (auto it = whole.playlistTrackCounts.cbegin(); it != whole.playlistTrackCounts.cend(); ++it) {
        const int count = it.value().toInt();
        if (count < 3) {
            continue;
        }
        const auto held = cache.heldInScope("engine", engineUtf8,
                                            seabass::domain::TrackScope::playlist(it.key().toStdString()));
        if (!held || static_cast<int>(*held) >= count) {
            continue;
        }
        if (smallest == 0 || count < smallest) {
            small = it.key();
            smallest = count;
            engineHeld = static_cast<int>(*held);
        }
    }
    check(!small.isEmpty(), "partial: the fixture has a playlist Engine holds fewer of than the summary counts");
    if (small.isEmpty()) {
        return;
    }
    // Only the Engine catalog stays held; rekordbox and OneLibrary are to
    // be read again.
    cache.invalidate("rekordbox", pioneerUtf8);
    cache.invalidate("onelibrary", pioneerUtf8);
    std::cout << "  scoped to a playlist of " << smallest << " tracks, the cache holding only Engine's " << engineHeld
              << "\n";
    SyncController fresh;
    const Scan scoped = scan(fresh, pioneer, engine, small);
    print(scoped);
    checkOneBar(scoped, "partial", false);
    check(scoped.stretches.size() > 3 && scoped.stretches[1].label == "Scanning rekordbox tracks",
          "partial: the unheld catalogs are read again");
    const StretchWeights &weights = SyncController::scanWeights();
    const size_t n = static_cast<size_t>(smallest);
    if (scoped.stretches.size() >= 4) {
        // The end of the bar, in the order the scan runs the stages: the
        // two comparisons, then the cue offset search (#163), then the
        // analysis check. Read from the end by the stage, not by a count
        // of stages: a stage added at the end moves every index.
        const Stretch &comparing = scoped.stretches[scoped.stretches.size() - 3];
        const Stretch &offsets = scoped.stretches[scoped.stretches.size() - 2];
        const Stretch &analysis = scoped.stretches.back();
        check(comparing.label == "Comparing cues" && comparing.units == 2 * weights.unitsOf("Comparing cues", n),
              "partial: the comparisons are planned at the remembered playlist size of " + std::to_string(n)
                  + " tracks (" + std::to_string(comparing.units) + " units, "
                      + std::to_string(2 * weights.unitsOf("Comparing cues", n)) + " planned)");
        check(offsets.label == "Checking cue offsets" && offsets.units == weights.unitsOf("Checking cue offsets", n),
              "partial: the cue offset search is planned at the remembered playlist size of " + std::to_string(n)
                  + " tracks (" + std::to_string(offsets.units) + " units)");
        check(analysis.label == "Checking beat grids and waveforms", "partial: the analysis check comes last");
    }
}

// Both catalogs with the analysis switches off: nothing of the analysis
// is planned, read or run, and the cue offset search (#121) is the last
// counted work of the scan. It has a stretch of its own on the bar,
// planned and weighted like the comparisons (#163): without one the bar
// sits at its total while the search works, invisible.
void noAnalysisCase(const fs::path &fixture, const fs::path &stick)
{
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    seabass::application::SyncAnalysisPolicy::set(false, false);
    const Scan s =
        scan(seabass::gui::pathToQString(stick / "PIONEER"), seabass::gui::pathToQString(stick / "Engine Library"));
    print(s);
    checkOneBar(s, "noanalysis");
    const StretchWeights &weights = SyncController::scanWeights();
    check(!s.stretches.empty() && s.stretches.back().label == "Checking cue offsets",
          "noanalysis: the cue offset search is the last stretch of the scan, on the bar");
    if (s.stretches.size() >= 2) {
        const Stretch &comparing = s.stretches[s.stretches.size() - 2];
        const Stretch &offsets = s.stretches.back();
        check(comparing.label == "Comparing cues", "noanalysis: the offset search runs after the comparisons");
        check(offsets.units > weights.weightOf("Checking cue offsets"),
              "noanalysis: the offset search takes more than one unit of the bar ("
                  + std::to_string(offsets.units) + " units)");
        check(offsets.start < static_cast<size_t>(s.total),
              "noanalysis: the bar is not full yet while the offset search works (starts at "
                  + std::to_string(offsets.start) + " of " + std::to_string(s.total) + ")");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: sync_scan_progress_test FIXTURE_DIR full|playlist|stale|partial|empty|rekordbox|engine|noanalysis\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = seabass::pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = seabass::testing::scratchRoot() / ("sync_scan_progress_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Both switches on: the analysis check is a stretch of the scan too.
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(true);
    seabass::application::SyncAnalysisPolicy::set(true, true);

    const fs::path stick = scratch / "stick";
    if (which == "full") {
        fullCase(fixture, stick);
    } else if (which == "playlist") {
        playlistCase(fixture, stick);
    } else if (which == "stale") {
        staleCase(fixture, stick);
    } else if (which == "wal") {
        walCase(fixture, stick);
    } else if (which == "during") {
        duringCase(fixture, stick);
    } else if (which == "partial") {
        partialCase(fixture, stick);
    } else if (which == "empty") {
        seabass::testing::makeEmptyLibrary(fixture, stick);
        const Scan s =
            scan(seabass::gui::pathToQString(stick / "PIONEER"), seabass::gui::pathToQString(stick / "Engine Library"));
        print(s);
        checkOneBar(s, "empty", false);
        // Four stretches a catalog, three catalogs, two comparisons, the
        // cue offset search and the analysis check: 16, a unit each,
        // weighed or not.
        check(s.total == 16, "empty: each stretch is planned at 1, the comparisons, the offset search and the analysis check included");
    } else if (which == "rekordbox") {
        fs::create_directories(stick);
        fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
        const Scan s = scan(seabass::gui::pathToQString(stick / "PIONEER"), QString());
        print(s);
        checkOneBar(s, "rekordbox");
    } else if (which == "engine") {
        fs::create_directories(stick);
        fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
        const Scan s = scan(QString(), seabass::gui::pathToQString(stick / "Engine Library"));
        print(s);
        checkOneBar(s, "engine");
    } else if (which == "noanalysis") {
        noAnalysisCase(fixture, stick);
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    fs::remove_all(scratch);
    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "sync_scan_progress_test " << which << ": passed\n";
    return 0;
}
