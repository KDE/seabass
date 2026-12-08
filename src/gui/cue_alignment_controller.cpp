// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/cue_alignment_controller.hpp"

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
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/seabass_settings.hpp"
#include "domain/mp3_lead_in.hpp"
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

// A library as the page names it, for the bar's steps.
std::string libraryName(const std::string &format)
{
    if (format == "engine") {
        return "Engine OS";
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
            progress.start("Reading Engine OS beat grids", 0);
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
        return row.ticked;
    case StagedRole:
        return row.staged;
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

void CueAlignmentListModel::setTicked(int row, bool ticked)
{
    if (row < 0 || row >= count() || m_rows[static_cast<std::size_t>(row)].ticked == ticked) {
        return;
    }
    m_rows[static_cast<std::size_t>(row)].ticked = ticked;
    emit dataChanged(index(row), index(row), {TickedRole});
}

void CueAlignmentListModel::setStaged(int row, bool staged)
{
    if (row < 0 || row >= count() || m_rows[static_cast<std::size_t>(row)].staged == staged) {
        return;
    }
    m_rows[static_cast<std::size_t>(row)].staged = staged;
    emit dataChanged(index(row), index(row), {StagedRole});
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
    QSettings settings = openSeabassSettings();
    settings.setValue(QLatin1String(ToleranceKey), ms);
    emit toleranceChanged();
    relist();
}

void CueAlignmentController::relist()
{
    std::vector<CueAlignmentListModel::Row> rows;
    QSet<QString> listed;
    if (m_result) {
        for (std::size_t i = 0; i < m_result->tracks.size(); ++i) {
            const MeasuredTrack &measured = m_result->tracks[i];
            const std::vector<domain::CueBeatDistance> off = domain::offBeatWithin(measured.alignment, m_toleranceMs);
            if (off.empty()) {
                continue;
            }
            CueAlignmentListModel::Row row;
            row.track = i;
            row.offCount = static_cast<int>(off.size());
            QStringList parts;
            for (const domain::CueBeatDistance &point : off) {
                row.largestOffMs = std::max(row.largestOffMs, wholeMs(point.offMs));
                parts << QStringLiteral("%1 %2 ms %3")
                             .arg(cueName(measured.track, measured.track.cues[point.cueIndex], point.loopEnd))
                             .arg(wholeMs(point.offMs))
                             .arg(point.offMs > 0 ? QStringLiteral("late") : QStringLiteral("early"));
            }
            row.detail = parts.join(QStringLiteral(", "));
            row.ticked = !measured.held() && m_ticked.contains(measured.key);
            row.staged = m_staged.contains(measured.key);
            listed.insert(measured.key);
            rows.push_back(std::move(row));
        }
    }
    // A track the tolerance no longer lists is no longer ticked.
    m_ticked.intersect(listed);
    m_model.reset(m_result, std::move(rows));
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
    return static_cast<int>(std::count_if(m_model.rows().begin(), m_model.rows().end(), [this](const auto &row) {
        return !m_model.trackOf(row).held();
    }));
}

namespace
{

// The audio files of the listed rows, held back or not.
std::set<std::string> songsOf(const CueAlignmentListModel &model, bool held)
{
    std::set<std::string> songs;
    for (const auto &row : model.rows()) {
        const MeasuredTrack &measured = model.trackOf(row);
        if (measured.held() == held) {
            songs.insert(measured.track.filePath.empty() ? measured.key.toStdString()
                                                         : application::normalizedPathKey(measured.track.filePath));
        }
    }
    return songs;
}

}  // namespace

int CueAlignmentController::alignableSongCount() const
{
    return static_cast<int>(songsOf(m_model, false).size());
}

int CueAlignmentController::heldSongCount() const
{
    // A song one library can align is counted there, not here as well.
    const std::set<std::string> alignable = songsOf(m_model, false);
    int count = 0;
    for (const std::string &song : songsOf(m_model, true)) {
        count += alignable.count(song) == 0 ? 1 : 0;
    }
    return count;
}

int CueAlignmentController::tickedCount() const
{
    return static_cast<int>(std::count_if(m_model.rows().begin(), m_model.rows().end(), [](const auto &row) { return row.ticked; }));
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

void CueAlignmentController::setTicked(int row, bool ticked)
{
    if (row < 0 || row >= m_model.count() || !m_staged.isEmpty()) {
        return;
    }
    const MeasuredTrack &measured = m_model.trackOf(m_model.rows()[static_cast<std::size_t>(row)]);
    if (measured.held()) {
        return;
    }
    if (ticked) {
        m_ticked.insert(measured.key);
    } else {
        m_ticked.remove(measured.key);
    }
    m_model.setTicked(row, ticked);
    emit listChanged();
}

void CueAlignmentController::tickAll(bool ticked)
{
    if (!m_staged.isEmpty()) {
        return;
    }
    for (int i = 0; i < m_model.count(); ++i) {
        const MeasuredTrack &measured = m_model.trackOf(m_model.rows()[static_cast<std::size_t>(i)]);
        if (measured.held()) {
            continue;
        }
        if (ticked) {
            m_ticked.insert(measured.key);
        } else {
            m_ticked.remove(measured.key);
        }
        m_model.setTicked(i, ticked);
    }
    emit listChanged();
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
    }
    m_session = session;
    if (!m_session) {
        return;
    }
    connect(m_session, &LibraryEditSession::stateChanged, this, &CueAlignmentController::writingChanged);
    connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
        const QString prefix = QStringLiteral("align-cues:");
        if (changeId.startsWith(prefix) && m_staged.remove(changeId.mid(prefix.size()))) {
            m_ticked.remove(changeId.mid(prefix.size()));
            m_rescanAfterSave = true;
        }
        // A save undone puts the cue points back where they were.
        if (changeId == QStringLiteral("undo:last-save")) {
            m_rescanAfterSave = true;
        }
    });
    connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &) {
        // What was written is read again: the cues are where they went,
        // and the list says what is left.
        if (m_rescanAfterSave) {
            m_rescanAfterSave = false;
            scan(m_rekordboxPath, m_enginePath);
        } else {
            relist();
        }
    });
    connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
        if (!m_staged.isEmpty()) {
            m_staged.clear();
            relist();
        }
    });
}

void CueAlignmentController::stage()
{
    setErrorMessage({});
    if (m_ticked.isEmpty() || !m_result) {
        return;
    }
    attachSession();
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
        return;
    }
    if (m_session->writing()) {
        setErrorMessage(QStringLiteral("A save is running. Stage more once it has finished."));
        return;
    }
    for (int i = 0; i < m_model.count(); ++i) {
        const CueAlignmentListModel::Row &row = m_model.rows()[static_cast<std::size_t>(i)];
        const MeasuredTrack &measured = m_model.trackOf(row);
        if (!row.ticked || row.staged || measured.held()) {
            continue;
        }
        // Aligned on the grid's own timeline, where they were measured,
        // and handed over on it (see AlignCuesChange).
        std::vector<domain::CuePoint> cues = measured.track.cues;
        for (domain::CuePoint &cue : cues) {
            cue.positionMs -= measured.gridShiftMs;
            if (cue.isLoop) {
                cue.loopEndMs -= measured.gridShiftMs;
            }
        }
        cues = domain::cuesAlignedToBeats(std::move(cues), measured.alignment, m_toleranceMs);
        if (!m_session->stage(std::make_unique<AlignCuesChange>(measured.path, measured.track, std::move(cues),
                                                                measured.gridShiftMs, row.offCount))) {
            // The session said why (another page's edits are staged).
            break;
        }
        m_staged.insert(measured.key);
        m_model.setStaged(i, true);
    }
    emit listChanged();
}

void CueAlignmentController::unstage()
{
    if (m_session) {
        for (const QString &key : m_staged) {
            m_session->unstage(QStringLiteral("align-cues:") + key);
        }
    }
    m_staged.clear();
    relist();
}

}  // namespace seabass::gui
