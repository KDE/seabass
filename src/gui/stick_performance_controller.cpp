// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "stick_performance_controller.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "gui/unsupported_schema.hpp"

#include <QDateTime>
#include <QLocale>
#include <QElapsedTimer>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>

#include "domain/filesystem_compatibility.hpp"
#include "domain/stick_performance.hpp"
#include "domain/stick_speed_series.hpp"

#include "application/phased_progress.hpp"
#include "gui/future_result.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/qt_path.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/benchmark/stick_performance_probe.hpp"
#include "infrastructure/benchmark/stick_surface_check.hpp"
#include "infrastructure/benchmark/stick_write_probe.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/local/stick_performance_history.hpp"
#include "infrastructure/local/stick_write_speed_history.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/scratch_dir_guard.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "storageprobe/walk_tree.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

QVariantMap toVariant(const infrastructure::system::StickHardwareInfo &hw,
                      const domain::FilesystemCompatibilityInfo &compat)
{
    QVariantMap m;
    m["filesystem"] = QString::fromStdString(hw.filesystem);
    m["displayName"] = QString::fromStdString(compat.displayName);
    m["recommendedForDjHardware"] = compat.recommendedForDjHardware;
    m["totalBytes"] = QVariant::fromValue<qulonglong>(hw.totalBytes);
    m["freeBytes"] = QVariant::fromValue<qulonglong>(hw.freeBytes);
    m["clusterBytes"] = QVariant::fromValue<qulonglong>(hw.clusterBytes);
    m["usbSpeedLabel"] = QString::fromStdString(hw.usbSpeedLabel);
    m["usbSpeedMbps"] = hw.usbSpeedMbps;
    m["usbPort"] = QString::fromStdString(hw.usbPort);
    m["stickIdentifier"] = QString::fromStdString(hw.stickIdentifier);
    return m;
}

QVariantMap toVariant(const domain::StickPerformanceMeasurement &m)
{
    QVariantMap v;
    v["streamingBytesPerSecond"] = m.streamingBytesPerSecond;
    v["randomReadMedianMs"] = m.randomReadMedianMs;
    v["randomReadP95Ms"] = m.randomReadP95Ms;
    v["randomReads"] = m.randomReads;
    v["randomReadOutliers"] = m.randomReadOutliers;
    v["smallFileOutliers"] = m.smallFileOutliers;
    v["smallFileOpensPerSecond"] = m.smallFileOpensPerSecond;
    v["smallFileMedianMs"] = m.smallFileMedianMs;
    v["smallFilesRead"] = m.smallFilesRead;
    v["catalogBytes"] = QVariant::fromValue<qulonglong>(m.catalogBytes);
    return v;
}

QString verdictKey(domain::Verdict verdict)
{
    switch (verdict) {
    case domain::Verdict::Fine:
        return QStringLiteral("fine");
    case domain::Verdict::Slower:
        return QStringLiteral("slower");
    case domain::Verdict::Sluggish:
        return QStringLiteral("sluggish");
    case domain::Verdict::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

QVariantMap toVariant(const domain::DjWorkloadScore &s)
{
    QVariantMap v;
    v["score"] = s.score;
    v["speedClass"] = QString::fromStdString(domain::speedClassLabel(s.speedClass));
    v["speedClassKey"] = [&] {
        switch (s.speedClass) {
        case domain::SpeedClass::VeryFast:
            return QStringLiteral("veryfast");
        case domain::SpeedClass::Fast:
            return QStringLiteral("fast");
        case domain::SpeedClass::Average:
            return QStringLiteral("average");
        case domain::SpeedClass::Slow:
            return QStringLiteral("slow");
        case domain::SpeedClass::VerySlow:
            return QStringLiteral("veryslow");
        case domain::SpeedClass::Unknown:
            break;
        }
        return QStringLiteral("unknown");
    }();
    v["browseScore"] = s.browseScore;
    v["trackLoadScore"] = s.trackLoadScore;
    v["mountScore"] = s.mountScore;
    v["browseActionSeconds"] = s.browseActionSeconds;
    v["trackLoadSeconds"] = s.trackLoadSeconds;
    v["mountSeconds"] = s.mountSeconds;
    v["setWaitSeconds"] = s.setWaitSeconds;
    v["referenceSetWaitSeconds"] = s.referenceSetWaitSeconds;
    v["setWaitText"] = QString::fromStdString(domain::describeSetWait(s));
    v["browseVerdict"] = verdictKey(s.browseVerdict);
    v["trackLoadVerdict"] = verdictKey(s.trackLoadVerdict);
    v["mountVerdict"] = verdictKey(s.mountVerdict);
    v["streamingVerdict"] = verdictKey(s.streamingVerdict);
    return v;
}

QVariantList toVariant(const std::vector<domain::PlayerAdvisory> &rows)
{
    QVariantList list;
    for (const auto &row : rows) {
        QVariantMap m;
        m["group"] = QString::fromStdString(row.group);
        m["players"] = QString::fromStdString(row.players);
        m["verdict"] = verdictKey(row.verdict);
        m["verdictLabel"] = QString::fromStdString(domain::verdictLabel(row.verdict));
        m["summary"] = QString::fromStdString(row.summary);
        list << m;
    }
    return list;
}

QVariantMap toVariant(const domain::StickWriteMeasurement &m)
{
    QVariantMap v;
    v["streamingWriteBytesPerSecond"] = m.streamingWriteBytesPerSecond;
    v["smallFileWritesPerSecond"] = m.smallFileWritesPerSecond;
    v["smallFileWriteMedianMs"] = m.smallFileWriteMedianMs;
    v["smallFilesWritten"] = m.smallFilesWritten;
    v["inPlaceUpdateMedianMs"] = m.inPlaceUpdateMedianMs;
    v["inPlaceUpdates"] = m.inPlaceUpdates;
    v["bytesWritten"] = QVariant::fromValue<qulonglong>(m.bytesWritten);
    return v;
}

QVariantMap toVariant(const domain::WriteWorkloadEstimate &e)
{
    QVariantMap v;
    v["cueSaveSeconds"] = e.cueSaveSeconds;
    v["cueSaveVerdict"] = verdictKey(e.cueSaveVerdict);
    v["cueSaveVerdictLabel"] = QString::fromStdString(domain::verdictLabel(e.cueSaveVerdict));
    v["exportTrackSeconds"] = e.exportTrackSeconds;
    v["exportHundredTracksSeconds"] = e.exportHundredTracksSeconds;
    v["exportVerdict"] = verdictKey(e.exportVerdict);
    v["exportVerdictLabel"] = QString::fromStdString(domain::verdictLabel(e.exportVerdict));
    return v;
}

std::string stickRootFromPaths(const QString &rekordboxPath, const QString &enginePath, const QString &mountPoint)
{
    if (!mountPoint.isEmpty()) {
        return mountPoint.toStdString();
    }
    if (!rekordboxPath.isEmpty()) {
        return pathToUtf8(pathFromQString(rekordboxPath).parent_path());
    }
    if (!enginePath.isEmpty()) {
        return pathToUtf8(pathFromQString(enginePath).parent_path());
    }
    return "";
}

// Every regular file under dir that `accept` likes, plus the folder
// count; best-effort, skipping anything that errors, like Library
// Statistics' own directory-size walk. With skipHidden, dot-folders
// (this app's own backups, the write test's scratch folder) and
// Windows' System Volume Information are left alone.
struct WalkResult
{
    std::vector<std::string> files;
    std::vector<std::uint64_t> sizes;  // parallel to files; the one stat the walk already paid for
    std::uint64_t folders = 0;
};

// The exclusions a whole-stick walk applies (see walk() below), as a
// descend rule countWalkSlices() can share.
bool descendIntoForSample(const std::string &relative, bool skipHidden)
{
    // The same exclusions Full Stick Backup applies (the recycle
    // bin, System Volume Information, this app's own backups and
    // locks), so a no-library measurement never samples deleted
    // files or backup archives as "audio".
    return !skipHidden || !infrastructure::stick_backup::isExcludedFromBackup(relative, true);
}

// What walk(dir, ..., skipHidden) will count on the bar: one unit per
// slice (storageprobe::countWalkSlices) and one for the rest.
std::size_t walkUnits(const fs::path &dir, bool skipHidden = false)
{
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec) || ec) {
        return 0;
    }
    return storageprobe::countWalkSlices(pathToUtf8(dir), [skipHidden](const std::string &relative) {
               return descendIntoForSample(relative, skipHidden);
           })
        + 1;
}

// `plannedUnits` is what walkUnits() counted for the same folder: the
// walk is one stretch of that many on `progress`, ticked as each slice is
// finished, its last unit the files above the slices.
template <typename Accept>
WalkResult walk(const fs::path &dir, Accept accept, const application::CancellationToken &cancel,
                application::ProgressReporter &progress, const std::string &label, std::size_t plannedUnits,
                bool skipHidden = false)
{
    WalkResult result;
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec) || ec) {
        return result;
    }
    progress.start(label, plannedUnits);

    // storageprobe::walkTree rather than recursive_directory_iterator: the
    // iterator abandons the whole walk on the first error, and on any macOS
    // stick that error is .Spotlight-V100 (EPERM, which
    // skip_permission_denied does not cover). A no-library measurement then
    // found no files to sample on a stick full of them.
    auto walked = storageprobe::walkTree(
        pathToUtf8(dir), [skipHidden](const std::string &relative) { return descendIntoForSample(relative, skipHidden); },
        [&cancel](std::uint64_t) { cancel.throwIfCancelled(); },
        [&cancel, &progress](std::uint64_t slicesDone) {
            cancel.throwIfCancelled();
            progress.tick(slicesDone);
        });
    progress.finish();

    result.folders = walked.folders;
    for (const auto &file : walked.files) {
        const std::string relative =
            pathToGenericUtf8(pathFromUtf8(file.path).lexically_relative(dir));
        if (skipHidden && infrastructure::stick_backup::isExcludedFromBackup(relative, false)) {
            continue;
        }
        if (accept(pathFromUtf8(file.path), file.size)) {
            result.files.push_back(file.path);
            result.sizes.push_back(file.size);
        }
    }
    return result;
}


QString trendStateKey(domain::TrendState state)
{
    switch (state) {
    case domain::TrendState::Steady:
        return QStringLiteral("steady");
    case domain::TrendState::Slowing:
        return QStringLiteral("slowing");
    case domain::TrendState::Worsened:
        return QStringLiteral("worsened");
    case domain::TrendState::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

QVariantMap toVariant(const domain::TrendAssessment &trend)
{
    QVariantMap t;
    t["state"] = trendStateKey(trend.state);
    t["summary"] = QString::fromStdString(trend.summary);
    t["earlierCount"] = trend.earlierCount;
    t["bestEarlierScore"] = trend.bestEarlierScore;
    return t;
}

domain::TrendPoint toTrendPoint(const infrastructure::local::StickPerformanceRecord &r)
{
    return {r.measuredAtUtc, r.score, r.randomReadMedianMs, r.outliers, r.wearState, r.usbSpeedMbps};
}

std::vector<domain::TrendPoint> earlierPoints(const infrastructure::local::StickPerformanceHistory &history,
                                              const std::string &stickIdentifier)
{
    std::vector<domain::TrendPoint> earlier;
    for (const auto &r : history.forStick(stickIdentifier)) {
        earlier.push_back(toTrendPoint(r));
    }
    return earlier;
}

// The trend line when the history could not be read or written: the
// same map shape toVariant(TrendAssessment) produces, so the QML reads
// one contract.
QVariantMap unavailableTrend(const QString &summary)
{
    QVariantMap t;
    t["state"] = QStringLiteral("unavailable");
    t["summary"] = summary;
    t["earlierCount"] = 0;
    t["bestEarlierScore"] = 0;
    return t;
}

// Every Nth of a sorted list, so the sample spreads over the whole
// library rather than clustering on one artist.
std::vector<std::string> spread(std::vector<std::string> files, std::size_t count)
{
    std::sort(files.begin(), files.end());
    if (files.size() <= count) {
        return files;
    }
    std::vector<std::string> out;
    std::size_t step = files.size() / count;
    for (std::size_t i = 0; i < files.size() && out.size() < count; i += step) {
        out.push_back(files[i]);
    }
    return out;
}

// The read probe's share of the bar. Its own count (files streamed,
// random reads, small files read) is known only once the sample is
// chosen, after the catalogs are read and the folders walked, so it gets
// a fixed share, the most it can count with the defaults (20 audio
// files, 300 reads, 150 analysis files), and moves through it in
// proportion: counted, but in its own units.
constexpr std::size_t kReadProbeUnits = 20 + 300 + 150;
// The write probe's share in a throwaway-file measurement, in its own
// units as they are: StickWriteProbe's options are fixed, so its total
// is known before it starts (see storageprobe::WriteProbeOptions).
std::size_t writeProbeUnits()
{
    const storageprobe::WriteProbeOptions o;
    constexpr std::uint64_t kMiB = 1024 * 1024;
    return static_cast<std::size_t>(o.streamingFiles) * ((o.streamingBytesPerFile + kMiB - 1) / kMiB)
        + static_cast<std::size_t>(o.smallFiles) + (o.inPlaceFileBytes + kMiB - 1) / kMiB
        + static_cast<std::size_t>(o.inPlaceUpdates);
}

std::string probeStepLabel(storageprobe::ProbeStep step, bool library)
{
    switch (step) {
    case storageprobe::ProbeStep::Streaming:
        return library ? "Streaming audio files" : "Streaming large files";
    case storageprobe::ProbeStep::RandomReads:
        return library ? "Reading audio files at random places" : "Reading large files at random places";
    case storageprobe::ProbeStep::SmallFiles:
        return library ? "Opening analysis files" : "Opening small files";
    case storageprobe::ProbeStep::StreamingWrite:
        return "Writing large throwaway files";
    case storageprobe::ProbeStep::SmallFileWrites:
        return "Writing small throwaway files";
    case storageprobe::ProbeStep::InPlaceUpdates:
        return "Updating a throwaway file in place";
    }
    return "Measuring";
}

// A probe's ProbeProgress as one stretch of `units` on `progress`: the
// first call opens the stretch, a new step is a phase, and the probe's
// own count is scaled onto the stretch (exact when they are the same).
storageprobe::ProbeProgress probeStretch(application::ProgressReporter &progress, std::size_t units, bool library)
{
    auto opened = std::make_shared<bool>(false);
    auto lastStep = std::make_shared<storageprobe::ProbeStep>();
    return [&progress, units, library, opened, lastStep](storageprobe::ProbeStep step, std::uint64_t done,
                                                         std::uint64_t total) {
        if (!*opened) {
            *opened = true;
            *lastStep = step;
            progress.start(probeStepLabel(step, library), units);
        } else if (step != *lastStep) {
            *lastStep = step;
            progress.phase(probeStepLabel(step, library));
        }
        progress.tick(total == 0 ? units : static_cast<std::size_t>(done * units / total));
    };
}

// Runs entirely on a background thread, no access to the controller.
// `reporter` gets one bar for the whole measurement (#58): counted first
// (see plan below), announced once, every stretch on it in turn.
StickPerformanceResult runMeasureTask(QString stickLabel, QString rekordboxPath, QString enginePath,
                                      QString mountPoint, bool useScratchFiles, bool alwaysRecord,
                                      std::shared_ptr<QtProgressReporter> reporter,
                                      application::CancellationToken cancel)
{
    StickPerformanceResult result;
    try {
        std::string stickRoot = stickRootFromPaths(rekordboxPath, enginePath, mountPoint);
        const fs::path analysisRoot = !rekordboxPath.isEmpty() ? pathFromQString(rekordboxPath) / "USBANLZ"
                                                                : fs::path();
        const fs::path overviewRoot = !enginePath.isEmpty()
            ? pathFromQString(enginePath) / "Database2" / "OverviewData"
            : fs::path();

        // The plan: the stick's facts (one unit), the catalog reads that
        // pick the audio sample, the walk for the analysis files (counted
        // in slices, storageprobe::countWalkSlices), then the probes.
        // Everything here costs a count(*) or a page-header sum per
        // catalog and a few directory listings, nothing per file.
        auto &catalogCache = LibraryCatalogCache::instance();
        std::optional<std::size_t> plannedTotal = 1;
        const auto plan = [&plannedTotal](std::optional<std::size_t> units) {
            plannedTotal = plannedTotal && units ? std::optional<std::size_t>(*plannedTotal + *units) : std::nullopt;
        };
        const bool library = !useScratchFiles && (!rekordboxPath.isEmpty() || !enginePath.isEmpty());
        if (useScratchFiles) {
            plan(writeProbeUnits());
        } else {
            if (!rekordboxPath.isEmpty()) {
                plan(catalogCache.plannedUnits("rekordbox", rekordboxPath.toStdString(),
                                               LibraryCatalogCache::Detail::Tracks, cancel));
            }
            if (!enginePath.isEmpty()) {
                plan(catalogCache.plannedUnits("engine", enginePath.toStdString(), LibraryCatalogCache::Detail::Tracks,
                                               cancel));
            }
        }
        // The walks the measurement will make for certain; the fallbacks
        // that run only when one finds nothing get one unit each, as they
        // are announced with no count (counting them first would cost a
        // walk's worth of listings on every stick for a case few have).
        const std::size_t analysisUnits = useScratchFiles ? 0 : walkUnits(analysisRoot);
        const std::size_t overviewUnits = useScratchFiles || !rekordboxPath.isEmpty() ? 0 : walkUnits(overviewRoot);
        const std::size_t stickUnits = library || useScratchFiles ? 0 : walkUnits(pathFromUtf8(stickRoot), true);
        if (!useScratchFiles) {
            plan(analysisUnits + overviewUnits + stickUnits);
            if (!rekordboxPath.isEmpty() && !enginePath.isEmpty()) {
                plan(1);  // Engine's overview data, when the export has no analysis files
            }
            if (library) {
                plan(1);  // the whole stick, when the library has no local files
            }
        }
        plan(kReadProbeUnits);
        cancel.throwIfCancelled();

        application::PhasedProgress progress(*reporter, useScratchFiles ? "Measuring with throwaway files" : "Measuring the stick",
                                             plannedTotal.value_or(0));
        progress.start("Reading the stick's facts", 0);
        auto hwInfo = infrastructure::system::readStickHardwareInfo(stickRoot, stickLabel.toStdString());
        auto compat = domain::FilesystemCompatibility::lookup(hwInfo.filesystem);
        result.filesystemInfo = toVariant(hwInfo, compat);
        progress.finish();

        std::vector<std::string> audioFiles;
        std::vector<std::string> smallFiles;
        std::vector<std::string> databaseFiles;
        std::size_t audioCount = 0;
        std::size_t smallCount = 0;
        std::uint64_t smallFolders = 0;
        QString sampleKind;
        std::optional<domain::StickWriteMeasurement> writeMeasurement;
        // Removes the scratch folder on every exit path of a throwaway-file
        // measurement, the one where the read probe threw included. The
        // shared move-only guard, not a local struct: see its header for
        // the emplace-with-a-temporary bug a copyable one caused once.
        std::optional<infrastructure::ScratchDirGuard> scratchGuard;

        if (useScratchFiles) {
            // A blank stick: the write test's own files are what gets
            // read back. Written and measured first, read second, removed
            // whatever happens in between.
            infrastructure::benchmark::ScratchFiles files;
            scratchGuard.emplace(pathFromUtf8(stickRoot)
                                 / infrastructure::benchmark::StickWriteProbe::kScratchFolderName);
            storageprobe::WriteProbeOptions writeOptions;
            writeOptions.onProgress = probeStretch(progress, writeProbeUnits(), false);
            writeMeasurement = infrastructure::benchmark::StickWriteProbe::run(stickRoot, cancel, writeOptions, &files);
            progress.finish();
            audioFiles = files.streamFiles;
            smallFiles = files.smallFiles;
            audioCount = audioFiles.size();
            smallCount = smallFiles.size();
            sampleKind = QStringLiteral("scratch");
        } else {
            // Audio sample: 20 real files spread through the catalog(s),
            // the same choice Library Statistics' old benchmark made.
            std::set<std::string> seen;
            auto &catalogCache = LibraryCatalogCache::instance();
            auto collect = [&](const char *format, const QString &path) {
                // Tracks: this page reads file paths and nothing else.
                auto tracks = catalogCache.tracksFor(format, path.toStdString(), LibraryCatalogCache::Detail::Tracks,
                                                     progress, cancel);
                for (const auto &t : tracks) {
                    if (!t.streamingSource.empty() || t.filePath.empty()) {
                        continue;
                    }
                    if (seen.insert(t.filePath).second) {
                        audioFiles.push_back(t.filePath);
                    }
                }
            };
            if (!rekordboxPath.isEmpty()) {
                collect("rekordbox", rekordboxPath);
                databaseFiles.push_back(rekordboxPath.toStdString() + "/rekordbox/export.pdb");
                // rekordbox 7 sticks carry OneLibrary's SQLite file too, and
                // the players that read it read all of it at insertion.
                if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordboxPath.toStdString())) {
                    databaseFiles.push_back(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(rekordboxPath.toStdString()));
                }
            }
            if (!enginePath.isEmpty()) {
                collect("engine", enginePath);
                databaseFiles.push_back(
                    pathToUtf8(pathFromQString(enginePath) / "Database2" / "m.db"));
            }

            // Small files: rekordbox's per-track analysis files, or
            // Engine's overview data when there is no rekordbox export.
            WalkResult analysis;
            if (!rekordboxPath.isEmpty()) {
                analysis = walk(analysisRoot,
                                [](const fs::path &path, std::uint64_t) { return path.filename() == "ANLZ0000.DAT"; },
                                cancel, progress, "Finding analysis files", analysisUnits);
            }
            if (analysis.files.empty() && !enginePath.isEmpty()) {
                // Planned in slices when there is no export; the fallback
                // behind an empty one is the uncounted unit planned above.
                analysis = walk(overviewRoot, [](const fs::path &, std::uint64_t) { return true; }, cancel, progress,
                                "Finding overview files", rekordboxPath.isEmpty() ? overviewUnits : 0);
            }
            sampleKind = QStringLiteral("library");

            if (audioFiles.empty()) {
                // No library, or one with no local files: any file on the
                // stick big enough to stream from and seek in will do, and
                // any small one stands in for an analysis file.
                auto everything = walk(pathFromUtf8(stickRoot),
                                       [](const fs::path &, std::uint64_t size) { return size >= 4 * 1024; }, cancel,
                                       progress, "Finding files to read", library ? 0 : stickUnits, true);
                analysis.folders = everything.folders;
                for (std::size_t i = 0; i < everything.files.size(); ++i) {
                    (everything.sizes[i] >= 64 * 1024 ? audioFiles : analysis.files).push_back(everything.files[i]);
                }
                if (!audioFiles.empty()) {
                    sampleKind = QStringLiteral("files");
                }
            }
            if (audioFiles.empty()) {
                result.needsScratchFiles = true;
                return result;
            }

            audioCount = audioFiles.size();
            audioFiles = spread(std::move(audioFiles), 20);
            smallCount = analysis.files.size();
            smallFolders = analysis.folders;
            // Shuffled with a fixed seed rather than spread: analysis
            // folders are named by hash, so neighbours in sorted order say
            // nothing, and a fixed seed keeps two runs comparable.
            smallFiles = analysis.files;
            std::shuffle(smallFiles.begin(), smallFiles.end(), std::mt19937(0x5EABA55u));
            if (smallFiles.size() > 150) {
                smallFiles.resize(150);
            }
        }

        infrastructure::benchmark::ProbeOptions readOptions;
        readOptions.onProgress = probeStretch(progress, kReadProbeUnits, sampleKind == QStringLiteral("library"));
        auto measurement =
            infrastructure::benchmark::StickPerformanceProbe::run(audioFiles, smallFiles, databaseFiles, cancel, readOptions);
        progress.finish();
        auto score = domain::scoreDjWorkload(measurement);
        result.measurement = toVariant(measurement);
        result.score = toVariant(score);
        result.advisories = toVariant(domain::advisePlayers(measurement, score));

        QVariantMap facts;
        facts["clusterBytes"] = QVariant::fromValue<qulonglong>(hwInfo.clusterBytes);
        facts["analysisFiles"] = QVariant::fromValue<qulonglong>(smallCount);
        facts["analysisFolders"] = QVariant::fromValue<qulonglong>(smallFolders);
        facts["audioFiles"] = QVariant::fromValue<qulonglong>(audioCount);
        facts["sampleKind"] = sampleKind;
        result.facts = facts;

        if (writeMeasurement) {
            result.writeMeasurement = toVariant(*writeMeasurement);
            result.writeEstimate = toVariant(domain::estimateWriteWorkloads(*writeMeasurement));
        }

        // The trend: everything measured before on this computer, then
        // this run appended, unless it is the page's own opening
        // measurement and the stick was recorded within the last day.
        try {
            infrastructure::local::StickPerformanceHistory history;
            history.adoptLegacyRecords(hwInfo.legacyStickIdentifier, hwInfo.stickIdentifier);
            auto earlier = earlierPoints(history, hwInfo.stickIdentifier);
            result.trend = toVariant(domain::assessTrend(score.score, measurement.randomReadMedianMs,
                                                         measurement.randomReadOutliers + measurement.smallFileOutliers,
                                                         {}, hwInfo.usbSpeedMbps, earlier));

            const QDateTime now = QDateTime::currentDateTimeUtc();
            const QDateTime newest = earlier.empty()
                ? QDateTime()
                : QDateTime::fromString(QString::fromStdString(earlier.back().measuredAtUtc), Qt::ISODate);
            const bool record = alwaysRecord || !newest.isValid() || newest.secsTo(now) > 24 * 60 * 60;
            // A measurement the page let go of (cancelled, superseded,
            // its stick pulled, the page gone) records nothing.
            cancel.throwIfCancelled();
            if (record) {
                infrastructure::local::StickPerformanceRecord line;
                line.measuredAtUtc = now.toString(Qt::ISODate).toStdString();
                line.stickIdentifier = hwInfo.stickIdentifier;
                line.stickLabel = stickLabel.toStdString();
                line.score = score.score;
                line.streamingBytesPerSecond = measurement.streamingBytesPerSecond;
                line.randomReadMedianMs = measurement.randomReadMedianMs;
                line.smallFileMedianMs = measurement.smallFileMedianMs;
                line.outliers = measurement.randomReadOutliers + measurement.smallFileOutliers;
                line.usbSpeedMbps = hwInfo.usbSpeedMbps;
                line.port = hwInfo.usbPort;
                history.append(line);
                result.recordedAtUtc = QString::fromStdString(line.measuredAtUtc);
            }
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &e) {
            // Not fatal to the measurement, but not silent either: with
            // no record there is no trend and no backup time estimate.
            result.trend = unavailableTrend(QStringLiteral("The measurement could not be recorded on this computer: %1")
                                                .arg(userFacingReadError(QString::fromStdString(e.what()))));
        }
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

QString wearStateKey(domain::WearState state)
{
    switch (state) {
    case domain::WearState::Healthy:
        return QStringLiteral("healthy");
    case domain::WearState::Watch:
        return QStringLiteral("watch");
    case domain::WearState::Failing:
        return QStringLiteral("failing");
    case domain::WearState::Unknown:
        break;
    }
    return QStringLiteral("unknown");
}

// Runs on a worker thread; progress goes back to the controller through
// queued calls, the same way StickBackupController's backup does.
StickWearResult runWearTask(std::string stickRoot, std::string stickLabel, std::string stickIdentifier,
                            std::string sessionRecordedAtUtc, domain::StickPerformanceMeasurement probe,
                            int currentScore, double usbSpeedMbps, std::string usbPort, application::CancellationToken cancel,
                            StickPerformanceController *controller)
{
    StickWearResult result;
    try {
        // Without a completed measurement there is no identifier on the
        // controller yet; the stick can still say who it is.
        std::string legacyStickIdentifier;
        if (stickIdentifier.empty()) {
            const auto hardware = infrastructure::system::readStickHardwareInfo(stickRoot, stickLabel);
            stickIdentifier = hardware.stickIdentifier;
            legacyStickIdentifier = hardware.legacyStickIdentifier;
        }
        QElapsedTimer sinceLast;
        sinceLast.start();
        auto progress = [&](std::uint64_t bytesDone, std::uint64_t bytesTotal, std::uint64_t filesDone,
                            std::uint64_t filesTotal) {
            // At most a few updates a second: a small-file walk would
            // otherwise flood the event loop.
            if (sinceLast.elapsed() < 200 && filesDone != filesTotal) {
                return;
            }
            sinceLast.restart();
            QMetaObject::invokeMethod(
                controller,
                [controller, bytesDone, bytesTotal, filesDone, filesTotal] {
                    controller->applyWearProgress(static_cast<qlonglong>(bytesDone), static_cast<qlonglong>(bytesTotal),
                                                  static_cast<qlonglong>(filesDone), static_cast<qlonglong>(filesTotal));
                },
                Qt::QueuedConnection);
        };
        auto check = infrastructure::benchmark::StickSurfaceCheck::run(stickRoot, progress, cancel);
        auto assessment = domain::assessWear(check, probe);

        QVariantMap c;
        c["filesRead"] = QVariant::fromValue<qulonglong>(check.filesRead);
        c["bytesRead"] = QVariant::fromValue<qulonglong>(check.bytesRead);
        c["medianBytesPerSecond"] = check.medianBytesPerSecond;
        c["seconds"] = check.seconds;
        QVariantList unreadable;
        for (const auto &path : check.unreadable) {
            unreadable << QString::fromStdString(path);
        }
        c["unreadable"] = unreadable;
        QVariantList slow;
        for (const auto &f : check.slow) {
            QVariantMap m;
            m["path"] = QString::fromStdString(f.path);
            m["bytesPerSecond"] = f.bytesPerSecond;
            slow << m;
        }
        c["slow"] = slow;
        result.check = c;

        QVariantMap a;
        a["state"] = wearStateKey(assessment.state);
        a["label"] = QString::fromStdString(assessment.label);
        a["summary"] = QString::fromStdString(assessment.summary);
        result.assessment = a;

        // Remembered with this session's measurement of the stick when
        // there is one; otherwise as a line of its own. Stamping whatever
        // record happened to be newest would attach today's finding to a
        // month-old measurement. The trend is recomputed either way, so
        // "was healthy in June, not now" can be said.
        if (!stickIdentifier.empty()) {
            try {
                infrastructure::local::StickPerformanceHistory history;
                const std::string wear = wearStateKey(assessment.state).toStdString();
                history.adoptLegacyRecords(legacyStickIdentifier, stickIdentifier);
                auto records = history.forStick(stickIdentifier);
                if (!records.empty() && !sessionRecordedAtUtc.empty() && records.back().measuredAtUtc == sessionRecordedAtUtc) {
                    history.setLatestWearState(stickIdentifier, wear);
                } else if (currentScore <= 0) {
                    // No measurement ran this session: a line with a zero
                    // score would sit in the trend as "85, 84, 0". The
                    // finding stays on the page; the history keeps to
                    // lines that were measured.
                } else {
                    infrastructure::local::StickPerformanceRecord line;
                    line.measuredAtUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toStdString();
                    line.stickIdentifier = stickIdentifier;
                    line.stickLabel = stickLabel;
                    line.score = currentScore;
                    line.randomReadMedianMs = probe.randomReadMedianMs;
                    line.smallFileMedianMs = probe.smallFileMedianMs;
                    line.streamingBytesPerSecond = probe.streamingBytesPerSecond;
                    line.outliers = probe.randomReadOutliers + probe.smallFileOutliers;
                    line.wearState = wear;
                    line.usbSpeedMbps = usbSpeedMbps;
                    line.port = usbPort;
                    history.append(line);
                    records = history.forStick(stickIdentifier);
                }
                if (!records.empty()) {
                    const auto &latest = records.back();
                    std::vector<domain::TrendPoint> earlier;
                    for (std::size_t i = 0; i + 1 < records.size(); ++i) {
                        earlier.push_back(toTrendPoint(records[i]));
                    }
                    result.trend = toVariant(domain::assessTrend(latest.score, latest.randomReadMedianMs, latest.outliers,
                                                                 wear, latest.usbSpeedMbps, earlier));
                }
            } catch (const std::exception &e) {
                result.trend = unavailableTrend(QStringLiteral("The wear result could not be recorded on this computer: %1")
                                                    .arg(userFacingReadError(QString::fromStdString(e.what()))));
            }
        }
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

StickPerformanceController::WriteTask &writeTaskForTesting()
{
    static StickPerformanceController::WriteTask task;
    return task;
}

StickWriteResult runWriteTask(std::string stickRoot, application::CancellationToken cancel)
{
    if (const auto &task = writeTaskForTesting()) {
        return task(stickRoot, cancel);
    }
    StickWriteResult result;
    try {
        auto measurement = infrastructure::benchmark::StickWriteProbe::run(stickRoot, cancel);
        result.measurement = toVariant(measurement);
        result.estimate = toVariant(domain::estimateWriteWorkloads(measurement));
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

}  // namespace

void StickPerformanceController::setWriteTaskForTesting(WriteTask task)
{
    writeTaskForTesting() = std::move(task);
}

StickPerformanceController::StickPerformanceController(QObject *parent) : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<StickPerformanceResult>::finished, this,
            &StickPerformanceController::onFinished);
    connect(&m_writeWatcher, &QFutureWatcher<StickWriteResult>::finished, this,
            &StickPerformanceController::onWriteFinished);
    connect(&m_writeRerun, &PulledTaskRerun::rerunNow, this,
            [this] { measureWrites(m_writeRekordboxPath, m_writeEnginePath, m_writeMountPoint); });
    connect(&m_writeRerun, &PulledTaskRerun::backWithProblems, this,
            &StickPerformanceController::setWriteErrorMessage);
    connect(&m_wearWatcher, &QFutureWatcher<StickWearResult>::finished, this,
            &StickPerformanceController::onWearFinished);
}

void StickPerformanceController::checkWear(const QString &stickLabel, const QString &rekordboxPath,
                                           const QString &enginePath, const QString &mountPoint)
{
    if (anyBusy()) {
        return;
    }
    std::string stickRoot = stickRootFromPaths(rekordboxPath, enginePath, mountPoint);
    if (stickRoot.empty()) {
        setWearErrorMessage(QStringLiteral("No stick to check."));
        return;
    }
    if (QString refusal = refuseBrowsedBackup(stickRoot, stickLabel); !refusal.isEmpty()) {
        setWearErrorMessage(refusal);
        return;
    }
    // The probe's tail counts feed the assessment when they exist; an
    // unmeasured stick is judged on the surface check alone.
    domain::StickPerformanceMeasurement probe;
    probe.randomReads = m_measurement.value("randomReads").toInt();
    probe.smallFilesRead = m_measurement.value("smallFilesRead").toInt();
    probe.randomReadOutliers = m_measurement.value("randomReadOutliers").toInt();
    probe.smallFileOutliers = m_measurement.value("smallFileOutliers").toInt();
    probe.randomReadMedianMs = m_measurement.value("randomReadMedianMs").toDouble();
    probe.smallFileMedianMs = m_measurement.value("smallFileMedianMs").toDouble();
    probe.streamingBytesPerSecond = m_measurement.value("streamingBytesPerSecond").toDouble();
    setWearErrorMessage({});
    m_wearBytesDone = m_wearBytesTotal = m_wearFilesDone = m_wearFilesTotal = 0;
    emit wearProgressChanged();
    setWearBusy(true);
    m_wearCancel = application::CancellationToken();
    m_wearWatcher.setFuture(QtConcurrent::run(runWearTask, stickRoot, stickLabel.toStdString(),
                                              m_filesystemInfo.value("stickIdentifier").toString().toStdString(),
                                              m_lastRecordedAtUtc.toStdString(), probe, m_score.value("score").toInt(),
                                              m_usbSpeedMbps, m_usbPort.toStdString(), m_wearCancel, this));
}

void StickPerformanceController::cancelWearCheck()
{
    if (m_wearBusy) {
        m_wearCancel.cancel();
    }
}

void StickPerformanceController::applyWearProgress(qlonglong bytesDone, qlonglong bytesTotal, qlonglong filesDone,
                                                   qlonglong filesTotal)
{
    m_wearBytesDone = bytesDone;
    m_wearBytesTotal = bytesTotal;
    m_wearFilesDone = filesDone;
    m_wearFilesTotal = filesTotal;
    emit wearProgressChanged();
}

void StickPerformanceController::onWearFinished()
{
    QString thrown;
    StickWearResult result = takeResult(m_wearWatcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    setWearBusy(false);
    if (result.cancelled) {
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        setWearErrorMessage(result.errorMessage);
        return;
    }
    m_wearCheck = result.check;
    m_wearAssessment = result.assessment;
    emit wearResultsChanged();
    if (!result.trend.isEmpty()) {
        m_trend = result.trend;
        emit resultsChanged();
    }
}

void StickPerformanceController::setWearBusy(bool busy)
{
    if (m_wearBusy == busy) {
        return;
    }
    m_wearBusy = busy;
    emit wearBusyChanged();
    emit anyBusyChanged();
}

void StickPerformanceController::setWearErrorMessage(const QString &message)
{
    if (m_wearErrorMessage == message) {
        return;
    }
    m_wearErrorMessage = message;
    emit wearErrorMessageChanged();
}

// The read measurement (m_measure) is let go of by its AsyncRequest; the
// one with scratch files writes to the stick and is waited for here, as
// are the write test and the wear check, which posts its progress to this
// object.
namespace
{

// "12 Dec": the day a stamp falls on, in the user's own month names.
QString dayText(const std::string &utc)
{
    const QDateTime when = QDateTime::fromString(QString::fromStdString(utc), Qt::ISODate);
    return when.isValid() ? QLocale().toString(when.toLocalTime().date(), QStringLiteral("d MMM")) : QString();
}

QVariantMap speedSeriesAnswer(const std::string &stickIdentifier, const std::string &port, double linkMbps,
                              const domain::PortChoice &choice)
{
    std::vector<domain::ReadSpeedSample> reads;
    for (const auto &r : infrastructure::local::StickPerformanceHistory().forStick(stickIdentifier)) {
        reads.push_back({r.measuredAtUtc, r.streamingBytesPerSecond, r.port, r.usbSpeedMbps});
    }
    const auto writes = infrastructure::local::StickWriteSpeedHistory().forStick(stickIdentifier);
    const domain::StickPort here{port, linkMbps};
    const std::string now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate).toStdString();
    const domain::SpeedSeries series = domain::buildSpeedSeries(reads, writes, here, choice, now);

    QVariantMap m;
    QVariantList lines;
    for (const domain::SpeedLine &line : series.lines) {
        QVariantList points;
        for (const domain::SpeedPoint &p : line.points) {
            points.append(QVariantMap{{"atUtc", QString::fromStdString(p.atUtc)}, {"mbps", p.mbps}});
        }
        lines.append(QVariantMap{{"port", QString::fromStdString(line.port)}, {"write", line.write}, {"points", points}});
    }
    m["lines"] = lines;
    QStringList ports;
    for (const std::string &p : series.ports) {
        ports << QString::fromStdString(p);
    }
    m["ports"] = ports;
    m["currentPort"] = QString::fromStdString(port);
    m["portChoiceAvailable"] = series.portChoiceAvailable;
    m["scope"] = series.scope == domain::PortScope::ThisPort ? "this" : series.scope == domain::PortScope::OnePort ? "port" : "all";
    m["scopePort"] = QString::fromStdString(series.scopePort);
    m["usualWriteMbps"] = series.usualWriteMbps.value_or(-1.0);
    m["bandBelowMbps"] = series.bandBelowMbps.value_or(-1.0);
    m["slowSinceUtc"] = series.slowSinceUtc ? QString::fromStdString(*series.slowSinceUtc) : QString();
    m["enoughForTrend"] = series.enoughForTrend;
    QString sentence;
    if (series.slowSinceUtc) {
        if (const auto warning = domain::slowWriteWarningFor(writes, here, now)) {
            sentence = QStringLiteral("Writes slowed down on %1: %2 MB/s, usually %3 MB/s in this port.")
                           .arg(dayText(*series.slowSinceUtc))
                           .arg(qRound(warning->nowBytesPerSec / 1.0e6))
                           .arg(qRound(warning->baselineBytesPerSec / 1.0e6));
        }
    }
    m["sentence"] = sentence;
    return m;
}

}  // namespace

void StickPerformanceController::showSpeeds(const QString &scope, const QString &port)
{
    const std::string identifier = m_filesystemInfo.value(QStringLiteral("stickIdentifier")).toString().toStdString();
    if (identifier.empty()) {
        return;  // nothing measured yet: no stick to draw
    }
    domain::PortChoice choice;
    choice.scope = scope == QLatin1String("port") ? domain::PortScope::OnePort
                   : scope == QLatin1String("all") ? domain::PortScope::AllPorts
                                                   : domain::PortScope::ThisPort;
    choice.port = port.toStdString();
    const std::uint64_t asked = ++m_speedAsked;
    const std::string here = m_usbPort.toStdString();
    const double link = m_usbSpeedMbps;
    m_speedWatcher.disconnect(this);
    connect(&m_speedWatcher, &QFutureWatcher<QVariantMap>::finished, this, [this, asked]() {
        if (asked != m_speedAsked) {
            return;  // a newer ask is on its way
        }
        QString thrown;
        QVariantMap answer = takeResult(m_speedWatcher, &thrown);
        if (!thrown.isEmpty()) {
            qWarning() << "The speed graph could not be built:" << thrown;
            return;
        }
        m_speedSeries = std::move(answer);
        emit speedSeriesChanged();
    });
    m_speedWatcher.setFuture(QtConcurrent::run([identifier, here, link, choice]() {
        return speedSeriesAnswer(identifier, here, link, choice);
    }));
}

StickPerformanceController::~StickPerformanceController()
{
    m_cancel.cancel();
    m_writeCancel.cancel();
    m_wearCancel.cancel();
    awaitQuietly(m_watcher);
    awaitQuietly(m_writeWatcher);
    awaitQuietly(m_wearWatcher);
    awaitQuietly(m_speedWatcher);
}

void StickPerformanceController::measureWrites(const QString &rekordboxPath, const QString &enginePath,
                                               const QString &mountPoint)
{
    if (anyBusy()) {
        return;
    }
    std::string stickRoot = stickRootFromPaths(rekordboxPath, enginePath, mountPoint);
    if (stickRoot.empty()) {
        setWriteErrorMessage(QStringLiteral("No stick to write a test onto."));
        return;
    }
    if (QString refusal = refuseBrowsedBackup(stickRoot, QString()); !refusal.isEmpty()) {
        setWriteErrorMessage(refusal);
        return;
    }
    if (QString refusal = refuseIfDjSoftwareRunning(); !refusal.isEmpty()) {
        setWriteErrorMessage(refusal);
        return;
    }
    QString problem;
    const bool held = holdStick(stickRoot, QString(),
                                [this, rekordboxPath, enginePath, mountPoint]() {
                                    measureWrites(rekordboxPath, enginePath, mountPoint);
                                },
                                &problem);
    setWriteErrorMessage(problem);
    if (!held) {
        return;
    }
    m_writeRekordboxPath = rekordboxPath;
    m_writeEnginePath = enginePath;
    m_writeMountPoint = mountPoint;
    m_writeRerun.begin(QStringLiteral("The write test"), {{qtPathFromUtf8(stickRoot), rekordboxPath, enginePath}});
    setWriteBusy(true);
    m_writeCancel = application::CancellationToken();
    // Awake for the write test: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Testing a USB stick's write speed"));
    m_writeWatcher.setFuture(QtConcurrent::run([keepAwake, stickRoot, cancel = m_writeCancel]() {
        return runWriteTask(stickRoot, cancel);
    }));
}

bool StickPerformanceController::holdStick(const std::string &stickRoot, const QString &stickLabel,
                                           std::function<void()> retry, QString *problem)
{
    const QString root = qtPathFromUtf8(stickRoot);
    m_stickHold.setActivity(QStringLiteral("speedTest"));
    const auto refusal = m_stickHold.acquire({EditSessionRegistry::instance()->libraryIdForPath(root)}, stickLabel,
                                             std::move(retry), {root},
                                             {stickRoot == m_readRoot ? m_strongIdAtRead : QString()});
    if (!refusal) {
        return true;
    }
    if (refusal->showsLockedDialog()) {
        emit lockRefused(refusal->holder, m_stickHold.refusedLibraryId());
    } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
        *problem = refusal->message;
    } else if (refusal->kind == DirectWriteHold::Refusal::Kind::Locked) {
        *problem = QStringLiteral("The lock that keeps other tasks off this stick could not be made on this computer. "
                                  "Nothing was written.");
    }
    return false;
}

void StickPerformanceController::cancelWrites()
{
    if (m_writeBusy) {
        m_writeCancel.cancel();
    }
}

void StickPerformanceController::onWriteFinished()
{
    QString thrown;
    StickWriteResult result = takeResult(m_writeWatcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_stickHold.release(result.errorMessage.isEmpty() && !result.cancelled);
    // Stopped by the user it stays stopped; failed because the stick went,
    // it runs again when it is back.
    {
        const bool runsAgain = !result.cancelled && !result.errorMessage.isEmpty();
        m_writeRerun.end(runsAgain, true, !runsAgain);
    }
    setWriteBusy(false);
    if (result.cancelled) {
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        setWriteErrorMessage(result.errorMessage);
        return;
    }
    m_writeMeasurement = result.measurement;
    m_writeEstimate = result.estimate;
    emit writeResultsChanged();
}

void StickPerformanceController::setWriteBusy(bool busy)
{
    if (m_writeBusy == busy) {
        return;
    }
    m_writeBusy = busy;
    emit writeBusyChanged();
    emit anyBusyChanged();
}

void StickPerformanceController::setWriteErrorMessage(const QString &message)
{
    if (m_writeErrorMessage == message) {
        return;
    }
    m_writeErrorMessage = message;
    emit writeErrorMessageChanged();
}

void StickPerformanceController::measure(const QString &stickLabel, const QString &rekordboxPath,
                                         const QString &enginePath, const QString &mountPoint, bool alwaysRecord)
{
    startMeasure(stickLabel, rekordboxPath, enginePath, mountPoint, false, alwaysRecord);
}

QString StickPerformanceController::refuseBrowsedBackup(const std::string &stickRoot, const QString &stickLabel)
{
    if (!stickRoot.empty() && infrastructure::local::isBrowsedBackupRoot(pathFromUtf8(stickRoot))) {
        return QString::fromStdString(infrastructure::local::browsedBackupRefusal(stickLabel.toStdString()));
    }
    return {};
}

void StickPerformanceController::measureWithScratchFiles(const QString &stickLabel, const QString &mountPoint)
{
    if (mountPoint.isEmpty()) {
        setErrorMessage(QStringLiteral("No stick to write a test onto."));
        return;
    }
    if (QString refusal = refuseIfDjSoftwareRunning(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return;
    }
    startMeasure(stickLabel, {}, {}, mountPoint, true, true);
}

void StickPerformanceController::startMeasure(const QString &stickLabel, const QString &rekordboxPath,
                                              const QString &enginePath, const QString &mountPoint,
                                              bool useScratchFiles, bool alwaysRecord)
{
    // A write or the wear check running refuses a measurement, as ever;
    // another measurement is the request's to serve or supersede.
    if (m_busy || m_writeBusy || m_wearBusy || (useScratchFiles && m_measure.busy())) {
        return;
    }
    if (rekordboxPath.isEmpty() && enginePath.isEmpty() && mountPoint.isEmpty()) {
        setErrorMessage(QStringLiteral("No stick to measure."));
        return;
    }
    if (QString refusal = refuseBrowsedBackup(stickRootFromPaths(rekordboxPath, enginePath, mountPoint), stickLabel);
        !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return;
    }
    setErrorMessage({});
    if (!useScratchFiles) {
        // A read, under the rule of docs/async-requests.md: cancel, a
        // pulled stick and leaving the page end it at once, and a worker
        // stuck on the stick is let go of rather than waited for. It froze
        // the window in the storm: the page went while the catalog read
        // could not see its token, and the destructor waited without end.
        const std::string stickRoot = stickRootFromPaths(rekordboxPath, enginePath, mountPoint);
        const QString key = QStringLiteral("%1|%2|%3|%4").arg(stickLabel, rekordboxPath, enginePath, mountPoint);
        if (m_measure.busy() && m_measure.key() == key) {
            return;  // served by the one running, its bar left as it is
        }
        m_readRoot = stickRoot;
        m_strongIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(qtPathFromUtf8(stickRoot));
        setMeasureProgress(0, 0, {});
        auto reporter = makeMeasureReporter(m_measure.speaksForNext());
        m_measure.start(key, qtPathFromUtf8(stickRoot),
                        [stickLabel, rekordboxPath, enginePath, mountPoint, alwaysRecord,
                         reporter](application::CancellationToken cancel) {
                            StickPerformanceResult result = runMeasureTask(stickLabel, rekordboxPath, enginePath, mountPoint,
                                                                           false, alwaysRecord, reporter, cancel);
                            if (result.cancelled) {
                                throw application::OperationCancelled();
                            }
                            return result;
                        },
                        {[this](StickPerformanceResult &&result) { applyResult(std::move(result)); },
                         [this](const QString &error) { setErrorMessage(error); },
                         [this]() { emit cancelled(); }});
        return;
    }
    // With scratch files it writes to the stick: a write, cancelled by
    // asking and waited for (see the destructor), with the stick held.
    QString problem;
    if (!holdStick(stickRootFromPaths(rekordboxPath, enginePath, mountPoint), stickLabel,
                   [this, stickLabel, mountPoint]() { measureWithScratchFiles(stickLabel, mountPoint); }, &problem)) {
        setErrorMessage(problem);
        return;
    }
    setMeasureProgress(0, 0, {});
    const std::uint64_t run = ++m_scratchRun;
    auto reporter = makeMeasureReporter([this, run]() { return m_busy && m_scratchRun == run; });
    setBusy(true);
    m_cancel = application::CancellationToken();
    m_watcher.setFuture(QtConcurrent::run(runMeasureTask, stickLabel, rekordboxPath, enginePath, mountPoint,
                                          useScratchFiles, alwaysRecord, reporter, m_cancel));
}

std::shared_ptr<QtProgressReporter> StickPerformanceController::makeMeasureReporter(std::function<bool()> speaks)
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    // One announcement per measurement (#58): runMeasureTask folds its
    // steps onto one bar and names each one as a phase.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, speaks](const QString &label, int total) {
        if (speaks()) {
            setMeasureProgress(0, total, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, speaks](const QString &label) {
        if (speaks()) {
            setMeasureProgress(m_measureCurrent, m_measureTotal, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, speaks](int done) {
        if (speaks()) {
            setMeasureProgress(done, m_measureTotal, m_measureLabel);
        }
    });
    return reporter;
}

void StickPerformanceController::setMeasureProgress(int current, int total, const QString &label)
{
    if (m_measureCurrent == current && m_measureTotal == total && m_measureLabel == label) {
        return;
    }
    m_measureCurrent = current;
    m_measureTotal = total;
    m_measureLabel = label;
    emit measureProgressChanged();
}

void StickPerformanceController::cancel()
{
    m_measure.cancel();
    if (m_busy) {
        m_cancel.cancel();
    }
}

void StickPerformanceController::onFinished()
{
    QString thrown;
    StickPerformanceResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_stickHold.release(result.errorMessage.isEmpty() && !result.cancelled);
    setBusy(false);
    applyResult(std::move(result));
}

void StickPerformanceController::applyResult(StickPerformanceResult &&result)
{
    if (result.cancelled) {
        emit cancelled();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
        return;
    }
    m_filesystemInfo = result.filesystemInfo;
    // With the stick's own link and port, before the blank-stick return below: the graph asks as the
    // results change, and must not take the last stick's port for this one's.
    m_usbSpeedMbps = result.filesystemInfo.value("usbSpeedMbps").toDouble();
    m_usbPort = result.filesystemInfo.value("usbPort").toString();
    m_needsScratchFiles = result.needsScratchFiles;
    if (result.needsScratchFiles) {
        emit resultsChanged();
        return;
    }
    m_measurement = result.measurement;
    m_score = result.score;
    m_advisories = result.advisories;
    m_facts = result.facts;
    m_trend = result.trend;
    if (!result.recordedAtUtc.isEmpty()) {
        m_lastRecordedAtUtc = result.recordedAtUtc;
    }
    m_measuredAt = QDateTime::currentDateTime().toString(QStringLiteral("d MMM yyyy, HH:mm"));
    emit resultsChanged();
    if (!result.writeEstimate.isEmpty()) {
        m_writeMeasurement = result.writeMeasurement;
        m_writeEstimate = result.writeEstimate;
        setWriteErrorMessage({});
        emit writeResultsChanged();
    }
}

void StickPerformanceController::setBusy(bool busy)
{
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    emit busyChanged();
    emit anyBusyChanged();
}

void StickPerformanceController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

}  // namespace seabass::gui
