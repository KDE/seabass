// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/cue_alignment_controller.hpp"
#include "gui/product_names.hpp"

#include <QSettings>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/phased_progress.hpp"
#include "domain/mp3_lead_in.hpp"
#include "domain/playlist_names.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr char ToleranceKey[] = "maintain/cueAlignToleranceMs";

// A rekordbox or OneLibrary row's grid, on rekordbox's timeline, where its
// cues are too: from the analysis file the row names, which is also where
// its cues are kept, else (a DeviceLibrary row naming none) by its id.
std::vector<double> rekordboxGridOf(const domain::Track &track, const fs::path &stickRoot, const std::string &pioneerRoot)
{
    try {
        if (!track.analysisFile.empty()) {
            const fs::path dat = stickRoot / pathFromUtf8(track.analysisFile.substr(track.analysisFile.front() == '/' ? 1 : 0));
            std::error_code ec;
            if (fs::is_regular_file(dat, ec)) {
                return infrastructure::rekordbox::pqtzBeatTimes(infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(dat)));
            }
        }
        std::vector<double> beats;
        if (track.format == "rekordbox") {
            for (const domain::Beat &beat : infrastructure::rekordbox::readBeatGrid(pioneerRoot, track.sourceId)) {
                beats.push_back(beat.timeMs);
            }
        }
        return beats;
    } catch (const std::exception &) {
        return {};
    }
}

// A cue as its library names it: rekordbox's pads by letter, Engine's by
// number (pad 1 is hot cue A).
QString cueName(const domain::Track &track, const domain::CuePoint &cue, bool loopEnd)
{
    const bool hot = cue.kind == domain::CuePoint::Kind::Hot;
    const int number = std::clamp(cue.hotCueNumber, 1, 26);
    QString name;
    if (!hot) {
        name = cue.isLoop ? QStringLiteral("Memory loop") : QStringLiteral("Memory cue");
    } else if (track.format == "engine") {
        name = (cue.isLoop ? QStringLiteral("Loop on pad %1") : QStringLiteral("Pad %1")).arg(number);
    } else {
        name = (cue.isLoop ? QStringLiteral("Loop %1") : QStringLiteral("Hot cue %1"))
                   .arg(QChar(QLatin1Char(static_cast<char>('A' + number - 1))));
    }
    return cue.isLoop && loopEnd ? name + QStringLiteral(" (end)") : name;
}

bool isMp3(const std::string &filePath)
{
    if (filePath.size() < 4) {
        return false;
    }
    std::string end = filePath.substr(filePath.size() - 4);
    std::transform(end.begin(), end.end(), end.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return end == ".mp3";
}

int wholeMs(double offMs)
{
    return std::max(1, static_cast<int>(std::lround(std::abs(offMs))));
}

// For each point, its own beat and up to `reach` beats either side of it,
// as the grid has them (#203): what a cue can be placed on by hand.
std::vector<std::vector<double>> beatsAroundPoints(const domain::CueBeatAlignment &alignment,
                                                    const std::vector<double> &beats, int reach)
{
    std::vector<std::vector<double>> around;
    around.reserve(alignment.points.size());
    for (const domain::CueBeatDistance &point : alignment.points) {
        const auto at = std::lower_bound(beats.begin(), beats.end(), point.beatMs - 0.001);
        const auto own = static_cast<std::ptrdiff_t>(at - beats.begin());
        const auto first = std::max<std::ptrdiff_t>(0, own - reach);
        const auto last = std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(beats.size()) - 1, own + reach);
        std::vector<double> some;
        for (auto i = first; i <= last; ++i) {
            some.push_back(beats[static_cast<std::size_t>(i)]);
        }
        around.push_back(std::move(some));
    }
    return around;
}

// The index of a point's own beat among the beats around it; -1 if none.
int ownBeatIndex(const std::vector<double> &around, double beatMs)
{
    for (std::size_t i = 0; i < around.size(); ++i) {
        if (std::abs(around[i] - beatMs) < 0.001) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Where a point placed `beats` from its own lands; nullopt past the grid
// or the reach.
std::optional<double> placedBeatMs(const MeasuredTrack &measured, int point, int beats)
{
    if (point < 0 || static_cast<std::size_t>(point) >= measured.beatsAround.size()
        || std::abs(beats) > CueAlignmentController::MaximumPlacementBeats) {
        return std::nullopt;
    }
    const std::vector<double> &around = measured.beatsAround[static_cast<std::size_t>(point)];
    const int own = ownBeatIndex(around, measured.alignment.points[static_cast<std::size_t>(point)].beatMs);
    const int at = own + beats;
    if (own < 0 || at < 0 || at >= static_cast<int>(around.size())) {
        return std::nullopt;
    }
    return around[static_cast<std::size_t>(at)];
}

// The track's cues on its grid's timeline, as a staged change hands them
// over: with its tick every listed point on its own beat, then each
// placed point on the beat it was placed on. A loop whose start moves
// keeps its length unless its end was moved too. Nullopt when a placement
// would put a cue before the track's start or a loop's end before its
// start.
std::optional<std::vector<domain::CuePoint>> stagedCues(const MeasuredTrack &measured, bool alignAll,
                                                        double toleranceMs, const std::map<int, int> &placed,
                                                        const std::vector<int> &listed, int *moved)
{
    std::vector<domain::CuePoint> cues = measured.track.cues;
    for (domain::CuePoint &cue : cues) {
        cue.positionMs -= measured.gridShiftMs;
        if (cue.isLoop) {
            cue.loopEndMs -= measured.gridShiftMs;
        }
    }
    if (alignAll) {
        cues = domain::cuesAlignedToBeats(std::move(cues), measured.alignment, toleranceMs);
    }
    const auto endMovedToo = [&](std::size_t cueIndex) {
        for (std::size_t p = 0; p < measured.alignment.points.size(); ++p) {
            const domain::CueBeatDistance &d = measured.alignment.points[p];
            if (d.cueIndex != cueIndex || !d.loopEnd) {
                continue;
            }
            const bool isListed = std::find(listed.begin(), listed.end(), static_cast<int>(p)) != listed.end();
            return placed.count(static_cast<int>(p)) > 0 || (alignAll && isListed);
        }
        return false;
    };
    for (const auto &[point, beats] : placed) {
        const std::optional<double> target = placedBeatMs(measured, point, beats);
        if (!target || *target < 0) {
            return std::nullopt;
        }
        const domain::CueBeatDistance &d = measured.alignment.points[static_cast<std::size_t>(point)];
        domain::CuePoint &cue = cues[d.cueIndex];
        if (d.loopEnd) {
            cue.loopEndMs = *target;
        } else {
            const double delta = *target - cue.positionMs;
            cue.positionMs = *target;
            if (cue.isLoop && !endMovedToo(d.cueIndex)) {
                cue.loopEndMs += delta;
            }
        }
    }
    int count = 0;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        const domain::CuePoint &cue = cues[i];
        if (cue.isLoop && cue.loopEndMs <= cue.positionMs) {
            return std::nullopt;
        }
        const domain::CuePoint &was = measured.track.cues[i];
        const bool startMoved = std::abs(cue.positionMs - (was.positionMs - measured.gridShiftMs)) > 0.001;
        const bool endMoved = cue.isLoop && std::abs(cue.loopEndMs - (was.loopEndMs - measured.gridShiftMs)) > 0.001;
        count += (startMoved ? 1 : 0) + (endMoved ? 1 : 0);
    }
    if (moved) {
        *moved = count;
    }
    return cues;
}

// A library as the page names it (FormatLabels.label), for the bar's steps.
std::string libraryName(const std::string &format)
{
    if (format == "engine") {
        return std::string(domain::product_names::kEngineDj);
    }
    return format == "onelibrary" ? "OneLibrary" : "DeviceLibrary";
}

}  // namespace

std::shared_ptr<const CueAlignmentScan> scanCueAlignment(const QString &rekordboxPath, const QString &enginePath,
                                                         application::ProgressReporter &reporter,
                                                         application::CancellationToken cancel)
{
    auto scan = std::make_shared<CueAlignmentScan>();
    const std::string pioneerRoot = rekordboxPath.toStdString();
    const std::string engineRoot = enginePath.toStdString();
    const fs::path stickRoot = pioneerRoot.empty() ? pathFromUtf8(engineRoot).parent_path() : pathFromUtf8(pioneerRoot).parent_path();

    // A DeviceLibrary row and a OneLibrary row that name one analysis file
    // are one cue source (see domain::Track::analysisFile): listed once,
    // as the DeviceLibrary row, whose write mirrors into OneLibrary.
    std::set<std::string> rekordboxAnalysisFiles;
    // And OneLibrary rows of one file naming one analysis file no
    // DeviceLibrary row names are one cue source too: listed once, as the
    // first of them, whose write keeps the others' cue tables in step
    // (AlignCuesChange). Keyed by the file and the analysis file, each as
    // normalizedPathKey spells it, as that write picks its rows
    // (OneLibraryCueWriter::contentIdsWithAnalysisOf()); a row whose path
    // could not be read is a source of its own, as it is to that write.
    std::set<std::pair<std::string, std::string>> oneLibrarySources;

    // The libraries there are, in the order they are measured: the
    // DeviceLibrary rows first, whose analysis files the OneLibrary rows
    // are told apart by.
    std::vector<std::pair<std::string, QString>> libraries;
    std::error_code ec;
    if (!pioneerRoot.empty() && fs::exists(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb", ec)) {
        libraries.emplace_back("rekordbox", rekordboxPath);
    }
    if (!pioneerRoot.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
        libraries.emplace_back("onelibrary", rekordboxPath);
    }
    if (!engineRoot.empty() && fs::exists(infrastructure::engine::engineMainDatabasePath(stickRoot), ec)) {
        libraries.emplace_back("engine", enginePath);
    }

    // One bar for the whole read (#58), counted first: what the catalog
    // cache still has to read of each library, a unit a track for its
    // measuring, and one for Engine's grids, read in one go. A library
    // that cannot be counted leaves the bar uncounted, as everywhere.
    auto &cache = LibraryCatalogCache::instance();
    std::optional<size_t> planned = 0;
    const auto plan = [&planned](std::optional<size_t> units) {
        planned = planned && units ? std::optional<size_t>(*planned + *units) : std::nullopt;
    };
    for (const auto &[format, path] : libraries) {
        plan(cache.plannedUnits(format, path.toStdString(), LibraryCatalogCache::Detail::Cues, cancel));
        // A library with no row still takes its one unit to measure.
        const std::optional<size_t> rows = cache.countTracks(format, path.toStdString(), cancel);
        plan(rows ? std::optional<size_t>(std::max<size_t>(*rows, 1)) : std::nullopt);
        if (format == "engine") {
            plan(1);
        }
    }
    application::PhasedProgress progress(reporter, "Measuring cue points against the beat grids", planned.value_or(0));

    const auto measure = [&](const std::string &format, const QString &path) {
        const std::vector<domain::Track> tracks =
            cache.tracksFor(format, path.toStdString(), LibraryCatalogCache::Detail::Cues, progress, cancel);
        scan->formats << QString::fromStdString(format);
        // Engine's grids in one opening of its database, for the rows
        // that will be measured.
        std::map<std::string, std::vector<domain::Beat>> engineGrids;
        if (format == "engine") {
            std::vector<std::string> ids;
            for (const domain::Track &track : tracks) {
                if (!track.cues.empty() && !track.cueRateUnverified && !track.engineCuesOnRekordboxTimeline) {
                    ids.push_back(track.sourceId);
                }
            }
            progress.start("Reading " + libraryName("engine") + " beat grids", 0);
            // A library that is locked is not one without grids.
            std::string error;
            engineGrids = infrastructure::engine::readBeatGrids(
                engineRoot, ids, [&cancel] { return cancel.cancelled(); }, &error);
            if (!error.empty()) {
                throw std::runtime_error(error);
            }
            progress.finish();
        }
        progress.start("Measuring " + libraryName(format) + " cue points", tracks.size());
        std::size_t done = 0;
        for (const domain::Track &track : tracks) {
            cancel.throwIfCancelled();
            progress.tick(done++);
            // Spelt as paths are compared: export.pdb pads the path, the
            // two catalogs may differ in case and separator.
            const std::string analysisKey =
                track.analysisFile.empty() ? std::string() : application::normalizedPathKey(track.analysisFile);
            if (format == "rekordbox" && !analysisKey.empty()) {
                rekordboxAnalysisFiles.insert(analysisKey);
            }
            // Cues it cannot all see are not rewritten (#263).
            if (track.cues.empty() || track.cuesDamaged) {
                continue;
            }
            if (format == "onelibrary" && rekordboxAnalysisFiles.count(analysisKey) > 0) {
                continue;
            }
            if (format == "onelibrary" && !analysisKey.empty() && !track.filePath.empty()
                && !oneLibrarySources.emplace(application::normalizedPathKey(track.filePath), analysisKey).second) {
                continue;
            }
            ++scan->tracksWithCues;
            // Cues whose place rests on a guessed sample rate, and an
            // Engine row still holding rekordbox's positions as its own
            // import left them, cannot be measured against Engine's grid.
            if (track.cueRateUnverified || (format == "engine" && track.engineCuesOnRekordboxTimeline)) {
                continue;
            }
            MeasuredTrack measured;
            std::vector<double> beats;
            if (format == "engine") {
                if (const auto grid = engineGrids.find(track.sourceId); grid != engineGrids.end()) {
                    for (const domain::Beat &beat : grid->second) {
                        beats.push_back(beat.timeMs);
                    }
                }
                // Engine's grid is on Engine's timeline; its cues were
                // read onto rekordbox's.
                measured.gridShiftMs = track.cueTimelineShiftMs;
            } else {
                beats = rekordboxGridOf(track, stickRoot, pioneerRoot);
            }
            if (beats.size() < 2) {
                continue;
            }
            ++scan->tracksMeasured;
            std::vector<domain::CuePoint> onGrid = track.cues;
            for (domain::CuePoint &cue : onGrid) {
                cue.positionMs -= measured.gridShiftMs;
                if (cue.isLoop) {
                    cue.loopEndMs -= measured.gridShiftMs;
                }
            }
            measured.alignment = domain::measureCuesAgainstBeats(onGrid, beats);
            // Kept only when some tolerance the page can set lists it.
            if (domain::offBeatWithin(measured.alignment, CueAlignmentController::MaximumToleranceMs).empty()) {
                continue;
            }
            // An Engine row of an MP3: what the file sits apart in the two
            // libraries, read from the file itself, whatever the
            // correction in Preferences is set to (with it off the reader
            // adds no shift, and the rows holding rekordbox's number are
            // off their grid by it all the same). Not readable: held too,
            // since it cannot be told from such a row.
            if (format == "engine" && isMp3(track.filePath)) {
                const std::optional<domain::Mp3LeadIn> leadIn = infrastructure::audio::readMp3LeadIn(track.filePath);
                const double apart = leadIn ? std::abs(domain::engineToRekordboxOffsetMs(*leadIn)) : 0.0;
                if (!leadIn) {
                    measured.offByLibraryOffset = true;
                } else if (apart > domain::CueOnBeatWithinMs) {
                    int off = 0;
                    bool all = true;
                    for (const domain::CueBeatDistance &point : measured.alignment.points) {
                        if (point.loopEnd || std::abs(point.offMs) <= domain::CueOnBeatWithinMs) {
                            continue;
                        }
                        ++off;
                        all = all && std::abs(std::abs(point.offMs) - apart) <= 2.5;
                    }
                    measured.offByLibraryOffset = off > 0 && all;
                }
            }
            measured.beatsAround = beatsAroundPoints(measured.alignment, beats,
                                                     CueAlignmentController::MaximumPlacementBeats);
            measured.key = junkKeyFor(track);
            measured.path = path;
            measured.track = track;
            scan->tracks.push_back(std::move(measured));
        }
        progress.finish();
    };

    for (const auto &[format, path] : libraries) {
        measure(format, path);
    }
    progress.done();
    std::stable_sort(scan->tracks.begin(), scan->tracks.end(), [](const MeasuredTrack &a, const MeasuredTrack &b) {
        return a.track.title != b.track.title ? a.track.title < b.track.title : a.track.format < b.track.format;
    });
    return scan;
}

// ---- The list ----

CueAlignmentListModel::CueAlignmentListModel(QObject *parent) : QAbstractListModel(parent) {}

int CueAlignmentListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariant CueAlignmentListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    const Row &row = m_rows[static_cast<std::size_t>(index.row())];
    const MeasuredTrack &measured = trackOf(row);
    switch (role) {
    case KeyRole:
        return measured.key;
    case FormatRole:
        return QString::fromStdString(measured.track.format);
    case TitleRole:
        return QString::fromStdString(measured.track.title);
    case ArtistRole:
        return QString::fromStdString(measured.track.artist);
    case OffCountRole:
        return row.offCount;
    case LargestOffMsRole:
        return row.largestOffMs;
    case DetailRole:
        return row.detail;
    case SameOffsetRole:
        return measured.held();
    case LibraryOffsetRole:
        return measured.offByLibraryOffset;
    case TickedRole:
        return row.staged;
    case StagedRole:
        return row.staged;
    case SourceIdRole:
        return QString::fromStdString(measured.track.sourceId);
    case LibraryPathRole:
        return measured.path;
    case DurationMsRole:
        return measured.track.durationSeconds * 1000.0;
    case CuePointsRole: {
        QVariantList points;
        for (const int p : row.listed) {
            const domain::CueBeatDistance &d = measured.alignment.points[static_cast<std::size_t>(p)];
            const domain::CuePoint &cue = measured.track.cues[d.cueIndex];
            const std::vector<double> &around = measured.beatsAround[static_cast<std::size_t>(p)];
            QVariantList beats;
            for (const double beat : around) {
                beats.append(beat);
            }
            const auto placed = row.placed.find(p);
            const bool isPlaced = placed != row.placed.end();
            double target = -1.0;
            if (isPlaced) {
                target = placedBeatMs(measured, p, placed->second).value_or(-1.0);
            } else if (row.alignAll) {
                target = d.beatMs;
            }
            points.append(QVariantMap{
                {QStringLiteral("point"), p},
                {QStringLiteral("name"), cueName(measured.track, cue, d.loopEnd)},
                {QStringLiteral("hot"), cue.kind == domain::CuePoint::Kind::Hot},
                {QStringLiteral("hotCueNumber"), cue.hotCueNumber},
                {QStringLiteral("color"), QString::fromStdString(cue.color)},
                {QStringLiteral("loopEnd"), d.loopEnd},
                {QStringLiteral("positionMs"), d.positionMs},
                {QStringLiteral("beatMs"), d.beatMs},
                {QStringLiteral("offMs"), d.offMs},
                {QStringLiteral("beats"), beats},
                {QStringLiteral("nearest"), ownBeatIndex(around, d.beatMs)},
                {QStringLiteral("placed"), isPlaced},
                {QStringLiteral("placedBeats"), isPlaced ? placed->second : 0},
                {QStringLiteral("targetMs"), target},
            });
        }
        return points;
    }
    case ChangedSinceChosenRole:
        return row.changedSinceChosen;
    }
    return {};
}

QHash<int, QByteArray> CueAlignmentListModel::roleNames() const
{
    return {
        {KeyRole, "key"},         {FormatRole, "format"},         {TitleRole, "title"},
        {ArtistRole, "artist"},   {OffCountRole, "offCount"},     {LargestOffMsRole, "largestOffMs"},
        {DetailRole, "detail"},   {SameOffsetRole, "sameOffset"}, {TickedRole, "ticked"},
        {StagedRole, "staged"},   {LibraryOffsetRole, "libraryOffset"},
        {SourceIdRole, "sourceId"}, {LibraryPathRole, "libraryPath"}, {DurationMsRole, "durationMs"},
        {CuePointsRole, "cuePoints"}, {ChangedSinceChosenRole, "changedSinceChosen"},
    };
}

QVariantMap CueAlignmentListModel::get(int row) const
{
    QVariantMap map;
    if (row < 0 || row >= count()) {
        return map;
    }
    const QHash<int, QByteArray> names = roleNames();
    for (auto it = names.begin(); it != names.end(); ++it) {
        map.insert(QString::fromLatin1(it.value()), data(index(row), it.key()));
    }
    return map;
}

void CueAlignmentListModel::reset(const std::shared_ptr<const CueAlignmentScan> &scan, std::vector<Row> rows)
{
    beginResetModel();
    m_scan = scan;
    m_rows = std::move(rows);
    endResetModel();
    emit countChanged();
}

void CueAlignmentListModel::setStaged(int row, bool staged)
{
    if (row < 0 || row >= count() || m_rows[static_cast<std::size_t>(row)].staged == staged) {
        return;
    }
    m_rows[static_cast<std::size_t>(row)].staged = staged;
    emit dataChanged(index(row), index(row), {StagedRole});
}

void CueAlignmentListModel::setPlacement(int row, std::map<int, int> placed, bool alignAll, bool staged)
{
    if (row < 0 || row >= count()) {
        return;
    }
    Row &r = m_rows[static_cast<std::size_t>(row)];
    r.placed = std::move(placed);
    r.alignAll = alignAll;
    r.staged = staged;
    r.changedSinceChosen = r.changedSinceChosen && !staged;  // chosen again
    emit dataChanged(index(row), index(row), {CuePointsRole, StagedRole, TickedRole, ChangedSinceChosenRole});
}

// ---- The controller ----

CueAlignmentController::CueAlignmentController(QObject *parent) : QObject(parent)
{
    m_toleranceMs = savedToleranceMs();
}

int CueAlignmentController::savedToleranceMs()
{
    QSettings settings = openSeabassSettings();
    return std::clamp(settings.value(QLatin1String(ToleranceKey), DefaultToleranceMs).toInt(), MinimumToleranceMs,
                      MaximumToleranceMs);
}

CueAlignmentController::~CueAlignmentController() = default;

bool CueAlignmentController::writing() const
{
    return m_session && m_session->writing();
}

void CueAlignmentController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

void CueAlignmentController::setToleranceMs(int ms)
{
    ms = std::clamp(ms, MinimumToleranceMs, MaximumToleranceMs);
    // What is staged was staged at the tolerance it shows: it does not
    // change under it.
    if (ms == m_toleranceMs || !m_staged.isEmpty()) {
        return;
    }
    m_toleranceMs = ms;
    m_savedTracks = -1;
    QSettings settings = openSeabassSettings();
    settings.setValue(QLatin1String(ToleranceKey), ms);
    emit toleranceChanged();
    relist();
}

void CueAlignmentController::setPlaylistName(const QString &name)
{
    if (name == m_playlistName) {
        return;
    }
    m_savedTracks = -1;
    m_playlistName = name;
    relist();
}

void CueAlignmentController::relist()
{
    std::vector<CueAlignmentListModel::Row> rows;
    m_hidden.clear();
    domain::PlaylistNames names;
    std::map<QString, int> counts;
    if (m_result) {
        for (const MeasuredTrack &measured : m_result->tracks) {
            for (const domain::PlaylistMembership &playlist : measured.track.playlists) {
                names.count(playlist);
            }
        }
        const std::string chosen = m_playlistName.toStdString();
        for (std::size_t i = 0; i < m_result->tracks.size(); ++i) {
            const MeasuredTrack &measured = m_result->tracks[i];
            if (m_written.contains(measured.key)) {
                continue;
            }
            const std::vector<domain::CueBeatDistance> off = domain::offBeatWithin(measured.alignment, m_toleranceMs);
            if (off.empty()) {
                continue;
            }
            const std::set<std::string> in = names.named(measured.track.playlists);
            for (const std::string &playlist : in) {
                ++counts[QString::fromStdString(playlist)];
            }
            CueAlignmentListModel::Row row;
            row.track = i;
            row.offCount = static_cast<int>(off.size());
            QStringList parts;
            for (const domain::CueBeatDistance &point : off) {
                for (std::size_t p = 0; p < measured.alignment.points.size(); ++p) {
                    const domain::CueBeatDistance &d = measured.alignment.points[p];
                    if (d.cueIndex == point.cueIndex && d.loopEnd == point.loopEnd) {
                        row.listed.push_back(static_cast<int>(p));
                        break;
                    }
                }
                row.largestOffMs = std::max(row.largestOffMs, wholeMs(point.offMs));
                parts << QStringLiteral("%1 %2 ms %3")
                             .arg(cueName(measured.track, measured.track.cues[point.cueIndex], point.loopEnd))
                             .arg(wholeMs(point.offMs))
                             .arg(point.offMs > 0 ? QStringLiteral("late") : QStringLiteral("early"));
            }
            row.detail = parts.join(QStringLiteral(", "));
            row.staged = m_staged.contains(measured.key);
            row.placed = m_placed.value(measured.key);
            row.alignAll = m_alignAll.contains(measured.key);
            row.changedSinceChosen = !row.staged && m_changed.has(measured.key);
            (chosen.empty() || in.count(chosen) > 0 ? rows : m_hidden).push_back(std::move(row));
        }
    }
    if (!m_playlistName.isEmpty()) {
        // Still the one chosen with none of its tracks left to align.
        counts.try_emplace(m_playlistName, 0);
    }
    QStringList playlistNames;
    QVariantMap playlistTrackCounts;
    for (const auto &[name, count] : counts) {
        playlistNames << name;
        playlistTrackCounts.insert(name, count);
    }
    // The rows that cannot be ticked go last, in a group of their own
    // (#395), each group in the scan's order. The list arrives whole, so
    // this sorts it once; a row never changes group between two lists.
    std::stable_partition(rows.begin(), rows.end(),
                          [this](const auto &row) { return !m_result->tracks[row.track].held(); });
    m_model.reset(m_result, std::move(rows));
    if (playlistNames != m_playlistNames || playlistTrackCounts != m_playlistTrackCounts) {
        m_playlistNames = std::move(playlistNames);
        m_playlistTrackCounts = std::move(playlistTrackCounts);
        emit playlistNamesChanged();
    }
    emit listChanged();
}

int CueAlignmentController::cuePointCount() const
{
    int count = 0;
    for (const auto &row : m_model.rows()) {
        count += row.offCount;
    }
    return count;
}

int CueAlignmentController::tickableCount() const
{
    const auto tickable = [this](const auto &row) {
        return !m_model.trackOf(row).held() && !row.changedSinceChosen;
    };
    return static_cast<int>(std::count_if(m_model.rows().begin(), m_model.rows().end(), tickable)
                            + std::count_if(m_hidden.begin(), m_hidden.end(), tickable));
}

namespace
{

// The audio files of the model's rows and the hidden ones, held back or not.
std::set<std::string> songsOf(const CueAlignmentListModel &model,
                              const std::vector<CueAlignmentListModel::Row> &hidden, bool held)
{
    std::set<std::string> songs;
    for (const auto *rows : {&model.rows(), &hidden}) {
        for (const auto &row : *rows) {
            const MeasuredTrack &measured = model.trackOf(row);
            if (measured.held() == held) {
                songs.insert(measured.track.filePath.empty() ? measured.key.toStdString()
                                                             : application::normalizedPathKey(measured.track.filePath));
            }
        }
    }
    return songs;
}

}  // namespace

int CueAlignmentController::alignableSongCount() const
{
    return static_cast<int>(songsOf(m_model, m_hidden, false).size());
}

int CueAlignmentController::heldSongCount() const
{
    // A song one library can align is counted there, not here as well.
    const std::set<std::string> alignable = songsOf(m_model, m_hidden, false);
    int count = 0;
    for (const std::string &song : songsOf(m_model, m_hidden, true)) {
        count += alignable.count(song) == 0 ? 1 : 0;
    }
    return count;
}

void CueAlignmentController::clearSaveReport()
{
    if (m_savedTracks >= 0) {
        m_savedTracks = -1;
        emit listChanged();
    }
}

QString CueAlignmentController::saveReport() const
{
    if (m_savedTracks < 0) {
        return {};
    }
    const auto count = [](int n, const char *one, const char *many) {
        return QStringLiteral("%1 %2").arg(n).arg(QLatin1String(n == 1 ? one : many));
    };
    QStringList parts;
    parts << (m_savedTracks == 0 ? QStringLiteral("No track was aligned.")
                                 : QStringLiteral("Aligned %1 in %2.")
                                       .arg(count(m_savedCues, "cue point", "cue points"),
                                            count(m_savedTracks, "track", "tracks")));
    if (m_savedSkipped > 0) {
        parts << (m_savedSkipped == 1 ? QStringLiteral("1 track was skipped.")
                                      : QStringLiteral("%1 tracks were skipped.").arg(m_savedSkipped));
    }
    // What stays listed and cannot be moved, over every playlist, as it
    // stands now: after the read that follows the save too.
    int byLibraryOffset = 0;
    int byShiftedGrid = 0;
    for (const auto *rows : {&m_model.rows(), &m_hidden}) {
        for (const auto &row : *rows) {
            const MeasuredTrack &measured = m_model.trackOf(row);
            if (measured.offByLibraryOffset) {
                byLibraryOffset += row.offCount;
            } else if (measured.held()) {
                byShiftedGrid += row.offCount;
            }
        }
    }
    QStringList held;
    if (byLibraryOffset > 0) {
        held << count(byLibraryOffset, "cue point", "cue points") + QStringLiteral(" off by the MP3's offset");
    }
    if (byShiftedGrid > 0) {
        held << count(byShiftedGrid, "cue point", "cue points") + QStringLiteral(" on a beat grid that looks shifted");
    }
    if (!held.isEmpty()) {
        parts << QStringLiteral("Left as they were: %1.").arg(held.join(QStringLiteral(", ")));
    }
    return parts.join(QLatin1Char(' '));
}

int CueAlignmentController::tickedCount() const
{
    return hiddenTickedCount()
        + static_cast<int>(std::count_if(m_model.rows().begin(), m_model.rows().end(),
                                         [](const auto &row) { return row.staged; }));
}

int CueAlignmentController::hiddenTickedCount() const
{
    return static_cast<int>(std::count_if(m_hidden.begin(), m_hidden.end(), [](const auto &row) { return row.staged; }));
}

int CueAlignmentController::stagedCount() const
{
    return static_cast<int>(m_staged.size());
}

void CueAlignmentController::scan(const QString &rekordboxPath, const QString &enginePath)
{
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    // The tolerance another page set since this one was made (Library
    // Health's card counts with whatever Align Cue Points was left at).
    // Not under staged changes, as in setToleranceMs(): a save that leaves
    // some staged reads the stick again, and they stay listed at the
    // tolerance they were staged at.
    if (const int saved = savedToleranceMs(); saved != m_toleranceMs && m_staged.isEmpty()) {
        m_toleranceMs = saved;
        emit toleranceChanged();
    }
    attachSession();
    setErrorMessage({});
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    const QString stickRoot = QString::fromStdString(pathToGenericUtf8(pathFromUtf8(any.toStdString()).parent_path()));
    setScanProgress(0, 0, {});
    AsyncRequest<std::shared_ptr<const CueAlignmentScan>>::Ending ending;
    ending.result = [this](std::shared_ptr<const CueAlignmentScan> &&result) {
        m_result = std::move(result);
        m_written.clear();
        emit scanChanged();
        relist();
    };
    ending.error = [this](const QString &message) {
        setErrorMessage(QStringLiteral("Could not read the stick's cue points and beat grids: %1").arg(message));
    };
    ending.cancelled = [] {};
    auto reporter = makeReporter();
    m_scan.restart(QStringLiteral("cue-alignment:") + any, stickRoot,
                   [rekordboxPath, enginePath, reporter](application::CancellationToken cancel) {
                       return scanCueAlignment(rekordboxPath, enginePath, *reporter, cancel);
                   },
                   std::move(ending));
}

std::shared_ptr<QtProgressReporter> CueAlignmentController::makeReporter()
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
    // One announcement per scan (#58), as StickStatisticsController's.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            setScanProgress(0, total, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setScanProgress(m_scanCurrent, m_scanTotal, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal, m_scanLabel);
        }
    });
    return reporter;
}

void CueAlignmentController::setScanProgress(int current, int total, const QString &label)
{
    if (m_scanCurrent == current && m_scanTotal == total && m_scanLabel == label) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    m_scanLabel = label;
    emit scanProgressChanged();
}

void CueAlignmentController::cancelScan()
{
    m_scan.cancel();
}

LibraryEditSession *CueAlignmentController::sessionToStageIn()
{
    attachSession();
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
        return nullptr;
    }
    if (m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return nullptr;
    }
    return m_session;
}

void CueAlignmentController::setTicked(int row, bool ticked)
{
    setErrorMessage({});
    if (row < 0 || row >= m_model.count() || !m_result) {
        return;
    }
    const CueAlignmentListModel::Row &r = m_model.rows()[static_cast<std::size_t>(row)];
    const MeasuredTrack &measured = m_model.trackOf(r);
    if (measured.held() || r.staged == ticked || !sessionToStageIn()) {
        return;
    }
    clearSaveReport();
    if (ticked) {
        m_alignAll.insert(measured.key);
        if (!stageRow(row)) {
            m_alignAll.remove(measured.key);
        }
    } else {
        unstageRow(row);
    }
    emit listChanged();
}

void CueAlignmentController::tickAll(bool ticked)
{
    if (!ticked) {
        unstage();
        return;
    }
    setErrorMessage({});
    if (!m_result || !sessionToStageIn()) {
        return;
    }
    clearSaveReport();
    // False when the session would not take it; it said why (another
    // page's edits are staged).
    const auto tick = [this](const CueAlignmentListModel::Row &row, const auto &stage) {
        const MeasuredTrack &measured = m_model.trackOf(row);
        // Nor one that changed on the stick since it was chosen (#425):
        // that one is looked at, and ticked, on its own.
        if (row.alignAll || measured.held() || row.changedSinceChosen) {
            return true;
        }
        m_alignAll.insert(measured.key);
        if (!stage()) {
            m_alignAll.remove(measured.key);
            return false;
        }
        return true;
    };
    bool taken = true;
    for (int i = 0; taken && i < m_model.count(); ++i) {
        taken = tick(m_model.rows()[static_cast<std::size_t>(i)], [&] { return stageRow(i); });
    }
    for (std::size_t i = 0; taken && i < m_hidden.size(); ++i) {
        CueAlignmentListModel::Row &row = m_hidden[i];
        taken = tick(row, [&] { return stageTrack(row); });
        row.staged = m_staged.contains(m_model.trackOf(row).key);
        row.alignAll = m_alignAll.contains(m_model.trackOf(row).key);
    }
    emit listChanged();
}

void CueAlignmentController::unstageRow(int row)
{
    const QString key = m_model.trackOf(m_model.rows()[static_cast<std::size_t>(row)]).key;
    m_placed.remove(key);
    m_alignAll.remove(key);
    if (m_session) {
        m_session->unstage(QStringLiteral("align-cues:") + key);
    }
    m_staged.remove(key);
    m_model.setPlacement(row, {}, false, false);
}

void CueAlignmentController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(any));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
        m_changed.clear();  // another stick's
    }
    m_session = session;
    if (!m_session) {
        return;
    }
    connect(m_session, &LibraryEditSession::stateChanged, this, &CueAlignmentController::writingChanged);
    connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
        const QString prefix = QStringLiteral("align-cues:");
        const QString key = changeId.startsWith(prefix) ? changeId.mid(prefix.size()) : QString();
        if (!key.isEmpty() && m_staged.contains(key)) {
            // Told of a track the save skipped too: nothing of it moved.
            const bool written = !m_session->lastSkippedIds().contains(changeId);
            // The cue points its change moved: every listed one when its
            // tick staged it, else the ones placed by hand.
            for (const auto *rows : {&m_model.rows(), &std::as_const(m_hidden)}) {
                for (const auto &row : *rows) {
                    if (written && m_model.trackOf(row).key == key) {
                        m_savingCues += static_cast<int>(row.alignAll ? row.listed.size() : row.placed.size());
                    }
                }
            }
            m_savingTracks += written ? 1 : 0;
            m_staged.remove(key);
            m_placed.remove(key);
            m_alignAll.remove(key);
            m_rescanAfterSave = true;
            m_written.insert(key);
            if (m_session->lastChangedSinceStagedIds().contains(changeId)) {
                m_changed.add({key});
            }
        }
        // A save undone puts the cue points back where they were.
        if (changeId == QStringLiteral("undo:last-save")) {
            m_savedTracks = -1;
            m_written.clear();
            m_rescanAfterSave = true;
        }
    });
    connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &) {
        // What was written is read again: the cues are where they went,
        // and the list says what is left. At once without what was
        // written: that read takes a while on a stick, may be cancelled
        // or fail, and the old places are not where the cues are now.
        // A track the save left alone is where it was.
        const QString prefix = QStringLiteral("align-cues:");
        int skipped = 0;
        for (const QString &id : m_session->lastSkippedIds()) {
            if (id.startsWith(prefix)) {
                m_written.remove(id.mid(prefix.size()));
                ++skipped;
            }
        }
        // Only a save that took up this page's changes has news for it.
        if (m_savingTracks > 0 || skipped > 0) {
            m_savedTracks = m_savingTracks;
            m_savedCues = m_savingCues;
            m_savedSkipped = skipped;
        }
        m_savingTracks = 0;
        m_savingCues = 0;
        relist();
        if (m_rescanAfterSave) {
            m_rescanAfterSave = false;
            scan(m_rekordboxPath, m_enginePath);
        }
    });
    connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
        if (!m_staged.isEmpty()) {
            m_staged.clear();
            m_placed.clear();
            m_alignAll.clear();
            relist();
        }
    });
}

bool CueAlignmentController::stageRow(int row)
{
    const CueAlignmentListModel::Row &r = m_model.rows()[static_cast<std::size_t>(row)];
    if (!stageTrack(r)) {
        return false;
    }
    const QString key = m_model.trackOf(r).key;
    m_model.setPlacement(row, m_placed.value(key), m_alignAll.contains(key), true);
    return true;
}

bool CueAlignmentController::stageTrack(const CueAlignmentListModel::Row &r)
{
    const MeasuredTrack &measured = m_model.trackOf(r);
    const bool alignAll = m_alignAll.contains(measured.key);
    const std::map<int, int> placed = m_placed.value(measured.key);
    int moved = 0;
    // Aligned on the grid's own timeline, where they were measured, and
    // handed over on it (see AlignCuesChange).
    std::optional<std::vector<domain::CuePoint>> cues =
        stagedCues(measured, alignAll, m_toleranceMs, placed, r.listed, &moved);
    if (!cues) {
        setErrorMessage(QStringLiteral("That beat would put a cue point before the start of the track or a loop's end "
                                       "before its start; nothing was changed."));
        return false;
    }
    if (!m_session->stage(std::make_unique<AlignCuesChange>(measured.path, measured.track, std::move(*cues),
                                                            measured.gridShiftMs, moved))) {
        // The session said why (another page's edits are staged).
        return false;
    }
    m_staged.insert(measured.key);
    m_changed.forget({measured.key});
    return true;
}

void CueAlignmentController::unstage()
{
    m_savedTracks = -1;
    if (m_session) {
        for (const QString &key : m_staged) {
            m_session->unstage(QStringLiteral("align-cues:") + key);
        }
    }
    m_staged.clear();
    m_placed.clear();
    m_alignAll.clear();
    relist();
}

bool CueAlignmentController::placeCue(int row, int point, int beatsFromItsOwn)
{
    setErrorMessage({});
    if (row < 0 || row >= m_model.count() || !m_result) {
        return false;
    }
    const CueAlignmentListModel::Row &r = m_model.rows()[static_cast<std::size_t>(row)];
    const MeasuredTrack &measured = m_model.trackOf(r);
    if (measured.held() || std::find(r.listed.begin(), r.listed.end(), point) == r.listed.end()
        || !placedBeatMs(measured, point, beatsFromItsOwn)) {
        return false;
    }
    if (!sessionToStageIn()) {
        return false;
    }
    clearSaveReport();
    const QString key = measured.key;
    const std::map<int, int> before = m_placed.value(key);
    m_placed[key][point] = beatsFromItsOwn;
    if (!stageRow(row)) {
        if (before.empty()) {
            m_placed.remove(key);
        } else {
            m_placed[key] = before;
        }
        return false;
    }
    emit listChanged();
    return true;
}

void CueAlignmentController::unplaceCue(int row, int point)
{
    if (row < 0 || row >= m_model.count() || !m_session || m_session->writing()) {
        return;
    }
    const CueAlignmentListModel::Row &r = m_model.rows()[static_cast<std::size_t>(row)];
    const QString key = m_model.trackOf(r).key;
    auto placed = m_placed.find(key);
    if (placed == m_placed.end() || placed->erase(point) == 0) {
        return;
    }
    clearSaveReport();
    if (placed->empty()) {
        m_placed.erase(placed);
    }
    if (!m_placed.contains(key) && !m_alignAll.contains(key)) {
        unstageRow(row);
    } else {
        stageRow(row);
    }
    emit listChanged();
}

}  // namespace seabass::gui
