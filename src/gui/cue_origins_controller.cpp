// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_names.hpp"
#include "gui/cue_origins_controller.hpp"
#include "gui/product_names.hpp"

#include <QDateTime>

#include <algorithm>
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
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/put_back_cues_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/metadata_row_text.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
namespace local = infrastructure::local;
using domain::CueOriginStanding;

namespace
{

// A library as the page names it (FormatLabels.label, as Align Cue Points does).
QString libraryLabel(const std::string &library)
{
    if (library == "engine") {
        return productName(domain::product_names::kEngineDj);
    }
    return library.rfind("onelibrary", 0) == 0 ? QStringLiteral("OneLibrary") : QStringLiteral("DeviceLibrary");
}

// A cue as its library names it: rekordbox's pads by letter, Engine's by
// number (pad 1 is hot cue A).
QString cueName(const std::string &library, const domain::CuePoint &cue)
{
    const int number = std::clamp(cue.hotCueNumber, 1, 26);
    if (cue.kind != domain::CuePoint::Kind::Hot) {
        return cue.isLoop ? QStringLiteral("Memory loop") : QStringLiteral("Memory cue");
    }
    if (library == "engine") {
        return (cue.isLoop ? QStringLiteral("Loop on pad %1") : QStringLiteral("Pad %1")).arg(number);
    }
    return (cue.isLoop ? QStringLiteral("Loop %1") : QStringLiteral("Hot cue %1"))
        .arg(QChar(QLatin1Char(static_cast<char>('A' + number - 1))));
}

// The path that moved a cue, as a person reads it.
QString pathName(const std::string &movedBy)
{
    static const std::map<std::string, QString> names = {
        {"align-cues", QStringLiteral("Align Cue Points")},
        {"cue-offset", QStringLiteral("Sync Cue Points' offset fix")},
        {"analyse-again", QStringLiteral("Analyse again")},
        {"restore-analysis", QStringLiteral("Restore original analysis")},
        {"export-sync", QStringLiteral("Sync after rekordbox Export")},
        {"put-back", QStringLiteral("putting it back")},
        {"sync", QStringLiteral("Sync Cue Points")},
        {"copy-cues", QStringLiteral("Copy Cues")},
        {"merge-cues", QStringLiteral("Merge Cues")},
        {"duplicate-repair", QStringLiteral("the duplicate repair")},
        {"cleanup", QStringLiteral("Clean Up")},
        {"restore-metadata", QStringLiteral("Restore Metadata")},
    };
    const auto it = names.find(movedBy);
    return it != names.end() ? it->second : QString::fromStdString(movedBy);
}

QString dayOf(std::int64_t unix)
{
    return unix > 0 ? QDateTime::fromSecsSinceEpoch(unix).toString(QStringLiteral("d MMM yyyy")) : QString();
}

// "First moved by Align Cue Points, 5 Dec 2026; then by Analyse again,
// 6 Dec 2026".
QString historyOf(const domain::CueOrigin &line)
{
    QString text = QStringLiteral("First moved by %1").arg(pathName(line.movedBy));
    if (const QString day = dayOf(line.firstUnix); !day.isEmpty()) {
        text += QStringLiteral(", ") + day;
    }
    if (line.lastUnix != line.firstUnix || line.lastBy != line.movedBy) {
        text += QStringLiteral("; then by %1").arg(pathName(line.lastBy.empty() ? line.movedBy : line.lastBy));
        if (const QString day = dayOf(line.lastUnix); !day.isEmpty()) {
            text += QStringLiteral(", ") + day;
        }
    }
    return text;
}

// The words of the box that puts a cue's first name or colour back too.
QString alsoText(bool sure, bool hasFirst, const QString &what)
{
    const QString verb = hasFirst ? QStringLiteral("put back the ") : QStringLiteral("take away the ");
    return (sure ? QStringLiteral("Also ") + verb : verb.left(1).toUpper() + verb.mid(1)) + what;
}

QString lineIdOf(const std::string &key, std::size_t row, std::size_t line)
{
    return QString::fromStdString(key) + QLatin1Char('|') + QString::number(row) + QLatin1Char('|')
        + QString::number(line);
}

}  // namespace

int CueOriginsTrack::away() const
{
    int n = 0;
    for (const CueOriginsRow &row : rows) {
        for (const auto &state : row.states) {
            n += state.standing == CueOriginStanding::Away ? 1 : 0;
        }
    }
    return n;
}

int CueOriginsTrack::movedSince() const
{
    int n = 0;
    for (const CueOriginsRow &row : rows) {
        for (const auto &state : row.states) {
            n += state.standing == CueOriginStanding::MovedSince ? 1 : 0;
        }
    }
    return n;
}

std::shared_ptr<const CueOriginsScan> scanCueOrigins(const QString &rekordboxPath, const QString &enginePath,
                                                     const QString &onlyFilePath,
                                                     application::ProgressReporter &reporter,
                                                     application::CancellationToken cancel)
{
    auto scan = std::make_shared<CueOriginsScan>();
    const std::string pioneerRoot = rekordboxPath.toStdString();
    const std::string engineRoot = enginePath.toStdString();
    const std::string anyRoot = pioneerRoot.empty() ? engineRoot : pioneerRoot;
    if (anyRoot.empty()) {
        return scan;
    }
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(anyRoot);
    const fs::path stick = pathFromUtf8(stickRoot);
    const local::StickCueOriginsStore store(stick);

    // Nothing recorded on this stick (or of this file): no catalog is read.
    std::error_code ec;
    const fs::path folder = local::cueOriginsFile(stick, "0").parent_path();
    std::string onlyKey;
    if (!onlyFilePath.isEmpty()) {
        onlyKey = analysisLedgerKeyOf(onlyFilePath.toStdString(), stickRoot);
        if (onlyKey.empty() || store.find(onlyKey).status != local::CueOriginsLookup::Status::Found) {
            return scan;
        }
    } else if (!fs::is_directory(folder, ec)) {
        return scan;
    }

    std::vector<std::pair<std::string, QString>> libraries;
    if (!pioneerRoot.empty() && fs::exists(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb", ec)) {
        libraries.emplace_back("rekordbox", rekordboxPath);
    }
    if (!pioneerRoot.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
        libraries.emplace_back("onelibrary", rekordboxPath);
    }
    if (!engineRoot.empty() && fs::exists(infrastructure::engine::engineMainDatabasePath(stick), ec)) {
        libraries.emplace_back("engine", enginePath);
    }

    auto &cache = LibraryCatalogCache::instance();
    std::optional<size_t> planned = 0;
    for (const auto &[format, path] : libraries) {
        const auto units = cache.plannedUnits(format, path.toStdString(), LibraryCatalogCache::Detail::Cues, cancel);
        planned = planned && units ? std::optional<size_t>(*planned + *units) : std::nullopt;
    }
    application::PhasedProgress progress(reporter, "Reading where the cue points were first", planned.value_or(0));

    // As Align Cue Points lists them: a OneLibrary row naming a
    // DeviceLibrary row's analysis files is that row's cue list, and
    // OneLibrary rows of one file naming one analysis file are one.
    std::set<std::string> rekordboxAnalysisFiles;
    std::set<std::pair<std::string, std::string>> oneLibrarySources;
    std::map<fs::path, local::StickCueOriginsStore::File> files;
    std::map<std::string, std::size_t> trackOfKey;
    std::set<std::string> unreadable;

    for (const auto &[format, path] : libraries) {
        const std::string catalogPath = path.toStdString();
        const std::vector<domain::Track> rows =
            cache.tracksFor(format, catalogPath, LibraryCatalogCache::Detail::Cues, progress, cancel);
        for (const domain::Track &row : rows) {
            cancel.throwIfCancelled();
            const std::string analysisKey =
                row.analysisFile.empty() ? std::string() : application::normalizedPathKey(row.analysisFile);
            if (format == "rekordbox" && !analysisKey.empty()) {
                rekordboxAnalysisFiles.insert(analysisKey);
            }
            if (row.cues.empty() || row.cuesDamaged || row.cueRateUnverified) {
                continue;
            }
            if (format == "onelibrary" && rekordboxAnalysisFiles.count(analysisKey) > 0) {
                continue;
            }
            if (format == "onelibrary" && !analysisKey.empty() && !row.filePath.empty()
                && !oneLibrarySources.emplace(application::normalizedPathKey(row.filePath), analysisKey).second) {
                continue;
            }
            const std::string key = cueOriginsKeyOf(catalogPath, row);
            if (key.empty() || (!onlyKey.empty() && key != onlyKey)) {
                continue;
            }
            const fs::path file = local::cueOriginsFile(stick, key);
            auto loaded = files.find(file);
            if (loaded == files.end()) {
                loaded = files.emplace(file, store.load(file)).first;
            }
            using Status = local::CueOriginsLookup::Status;
            local::CueOriginsLookup found;
            if (loaded->second.status == Status::Found) {
                found = local::lookupCueOrigins(loaded->second.content, key);
            } else {
                found.status = loaded->second.status;
                found.error = loaded->second.error;
            }
            // Kept by a Seabass before 2fc51b528 under the name's old key (#487).
            if (const std::string earlier = local::earlierCueOriginsKey(key); found.status == Status::None && !earlier.empty()) {
                const fs::path earlierFile = local::cueOriginsFile(stick, earlier);
                auto there = files.find(earlierFile);
                if (there == files.end()) {
                    there = files.emplace(earlierFile, store.load(earlierFile)).first;
                }
                if (there->second.status == Status::Found) {
                    if (local::CueOriginsLookup before = local::lookupCueOrigins(there->second.content, earlier);
                        before.status == Status::Found) {
                        before.record.pathKey = key;
                        found = std::move(before);
                    }
                }
            }
            if (found.status != Status::Found) {
                if (found.status != Status::None) {
                    unreadable.insert(key);
                }
                continue;
            }
            CueOriginsRow listed;
            listed.path = path;
            listed.track = row;
            listed.library = cueOriginsLibraryOf(format, row.analysisFile);
            listed.gridShiftMs = format == "engine" ? row.cueTimelineShiftMs : 0.0;
            listed.now = row.cues;
            for (domain::CuePoint &cue : listed.now) {
                cue.positionMs -= listed.gridShiftMs;
                if (cue.isLoop) {
                    cue.loopEndMs -= listed.gridShiftMs;
                }
            }
            listed.states = domain::cueOriginStandings(found.record, listed.library, listed.now);
            const bool any = std::any_of(listed.states.begin(), listed.states.end(), [](const auto &state) {
                return state.standing != CueOriginStanding::Back;
            });
            if (!any) {
                continue;
            }
            auto [at, added] = trackOfKey.emplace(key, scan->tracks.size());
            if (added) {
                CueOriginsTrack track;
                track.key = key;
                track.record = found.record;
                scan->tracks.push_back(std::move(track));
            }
            scan->tracks[at->second].rows.push_back(std::move(listed));
        }
    }
    progress.done();
    scan->unreadableRecords = static_cast<int>(unreadable.size());
    std::stable_sort(scan->tracks.begin(), scan->tracks.end(), [](const CueOriginsTrack &a, const CueOriginsTrack &b) {
        return a.rows.front().track.title < b.rows.front().track.title;
    });
    return scan;
}

// ---- The list ----

CueOriginsListModel::CueOriginsListModel(QObject *parent) : QAbstractListModel(parent) {}

int CueOriginsListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariant CueOriginsListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    const Entry &entry = m_entries[static_cast<std::size_t>(index.row())];
    const CueOriginsTrack &track = trackOf(entry);
    // The cover plays the first row's copy, DeviceLibrary's before Engine's.
    const CueOriginsRow &first = track.rows.front();
    switch (role) {
    case KeyRole:
        return QString::fromStdString(track.key);
    case TitleRole:
        return QString::fromStdString(first.track.title.empty() ? first.track.filename : first.track.title);
    case ArtistRole:
        return QString::fromStdString(first.track.artist);
    case ArtworkPathRole:
        return QString::fromStdString(first.track.artworkPath);
    case FormatRole:
        return QString::fromStdString(first.track.format);
    case LibraryPathRole:
        return first.path;
    case SourceIdRole:
        return QString::fromStdString(first.track.sourceId);
    case FilePathRole:
        return QString::fromStdString(first.track.filePath);
    case CuesRole:
        return metadataCueList(first.track.cues);
    case LinesRole:
        return entry.lines;
    case AwayCountRole:
        return entry.away;
    case SelectedCountRole:
        return entry.selected;
    case SureCountRole:
        return entry.sure;
    case SureSelectedCountRole:
        return entry.sureSelected;
    case StagedRole:
        return entry.staged;
    }
    return {};
}

QHash<int, QByteArray> CueOriginsListModel::roleNames() const
{
    return {
        {KeyRole, "key"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {ArtworkPathRole, "artworkPath"},
        {FormatRole, "format"},
        {LibraryPathRole, "libraryPath"},
        {SourceIdRole, "sourceId"},
        {FilePathRole, "filePath"},
        {CuesRole, "cues"},
        {LinesRole, "lines"},
        {AwayCountRole, "awayCount"},
        {SelectedCountRole, "selectedCount"},
        {SureCountRole, "sureCount"},
        {SureSelectedCountRole, "sureSelectedCount"},
        {StagedRole, "staged"},
    };
}

QVariantMap CueOriginsListModel::get(int row) const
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

void CueOriginsListModel::reset(const std::shared_ptr<const CueOriginsScan> &scan, std::vector<Entry> entries)
{
    beginResetModel();
    m_scan = scan;
    m_entries = std::move(entries);
    endResetModel();
    emit countChanged();
}

void CueOriginsListModel::update(int row, Entry entry)
{
    if (row < 0 || row >= count()) {
        return;
    }
    m_entries[static_cast<std::size_t>(row)] = std::move(entry);
    emit dataChanged(index(row), index(row), {LinesRole, SelectedCountRole, SureCountRole, SureSelectedCountRole, StagedRole, AwayCountRole});
}

// ---- The controller ----

CueOriginsController::CueOriginsController(QObject *parent) : QObject(parent) {}

CueOriginsController::~CueOriginsController() = default;

bool CueOriginsController::writing() const
{
    return m_session && m_session->writing();
}

void CueOriginsController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

void CueOriginsController::setOnlyFilePath(const QString &path)
{
    if (m_onlyFilePath != path) {
        m_onlyFilePath = path;
        emit scanChanged();
    }
}

void CueOriginsController::setPlaylistName(const QString &name)
{
    if (m_playlistName == name || !m_staged.isEmpty()) {
        return;
    }
    m_playlistName = name;
    // What is chosen and no longer listed is not staged unseen.
    clearSelection();
    relist();
}

bool CueOriginsController::listed(const CueOriginsTrack &track) const
{
    if (m_onlyFilePath.isEmpty() && track.away() == 0) {
        return false;
    }
    if (m_playlistName.isEmpty()) {
        return true;
    }
    const domain::PlaylistChoice picked(m_playlistName.toStdString(), {});
    for (const CueOriginsRow &row : track.rows) {
        for (const domain::PlaylistMembership &playlist : row.track.playlists) {
            if (picked.holds(playlist)) {
                return true;
            }
        }
    }
    return false;
}

CueOriginsListModel::Entry CueOriginsController::entryFor(std::size_t index) const
{
    CueOriginsListModel::Entry entry;
    entry.track = index;
    const CueOriginsTrack &track = m_result->tracks[index];
    entry.staged = m_staged.contains(QString::fromStdString(track.key));
    for (std::size_t r = 0; r < track.rows.size(); ++r) {
        const CueOriginsRow &row = track.rows[r];
        for (const domain::CueOriginLineState &state : row.states) {
            if (state.standing == CueOriginStanding::Back) {
                continue;
            }
            const domain::CueOrigin &line = track.record.cues[state.line];
            const bool away = state.standing == CueOriginStanding::Away;
            const QString id = lineIdOf(track.key, r, state.line);
            const bool selected = away && m_selected.contains(id);
            QVariantMap map;
            map.insert(QStringLiteral("id"), id);
            map.insert(QStringLiteral("library"), libraryLabel(row.library));
            map.insert(QStringLiteral("cue"), cueName(row.library, line.origin));
            map.insert(QStringLiteral("hot"), line.origin.kind == domain::CuePoint::Kind::Hot);
            const domain::CuePoint &look = away ? state.back : line.origin;
            map.insert(QStringLiteral("colour"), QString::fromStdString(look.color));
            map.insert(QStringLiteral("name"), QString::fromStdString(look.comment));
            const domain::CuePoint now = away && state.cue ? row.now[*state.cue] : domain::CuePoint{};
            const QString firstName = QString::fromStdString(line.origin.comment);
            const QString name = firstName.isEmpty()
                ? QString::fromStdString(domain::withoutTrailingNuls(now.comment)) : firstName;
            map.insert(QStringLiteral("sure"), state.changes);
            map.insert(QStringLiteral("alsoName"),
                       state.offersName ? alsoText(state.changes, !firstName.isEmpty(),
                                                   QStringLiteral("name \"") + name + QLatin1Char('"'))
                                        : QString());
            map.insert(QStringLiteral("alsoNameOn"), selected && m_alsoName.contains(id));
            map.insert(QStringLiteral("alsoColour"),
                       state.offersColour ? alsoText(state.changes, domain::hasColour(line.origin.color), QStringLiteral("colour"))
                                          : QString());
            map.insert(QStringLiteral("alsoColourOn"), selected && m_alsoColour.contains(id));
            map.insert(QStringLiteral("colourNow"), QString::fromStdString(now.color));
            map.insert(QStringLiteral("colourFirst"), QString::fromStdString(line.origin.color));
            map.insert(QStringLiteral("firstMs"), line.origin.positionMs);
            const double nowMs = away && state.cue ? row.now[*state.cue].positionMs : -1.0;
            map.insert(QStringLiteral("nowMs"), nowMs);
            map.insert(QStringLiteral("offMs"), away ? static_cast<int>(std::lround(nowMs - line.origin.positionMs)) : 0);
            map.insert(QStringLiteral("history"), historyOf(line));
            map.insert(QStringLiteral("standing"), away ? QStringLiteral("away") : QStringLiteral("movedSince"));
            map.insert(QStringLiteral("selected"), selected);
            entry.lines.append(map);
            entry.away += away ? 1 : 0;
            entry.selected += selected ? 1 : 0;
            entry.sure += away && state.changes ? 1 : 0;
            entry.sureSelected += selected && state.changes ? 1 : 0;
        }
    }
    return entry;
}

void CueOriginsController::relist()
{
    std::vector<CueOriginsListModel::Entry> entries;
    if (m_result) {
        for (std::size_t i = 0; i < m_result->tracks.size(); ++i) {
            if (listed(m_result->tracks[i])) {
                entries.push_back(entryFor(i));
            }
        }
    }
    m_model.reset(m_result, std::move(entries));
    emit listChanged();
}

int CueOriginsController::awayTrackCount() const
{
    if (!m_result) {
        return 0;
    }
    return static_cast<int>(std::count_if(m_result->tracks.begin(), m_result->tracks.end(),
                                          [](const CueOriginsTrack &track) { return track.away() > 0; }));
}

int CueOriginsController::awayCount() const
{
    int n = 0;
    for (const auto &entry : m_model.entries()) {
        n += entry.away;
    }
    return n;
}

int CueOriginsController::selectableCount() const
{
    int n = 0;
    for (const auto &entry : m_model.entries()) {
        n += entry.sure - entry.sureSelected;
    }
    return n;
}

int CueOriginsController::movedSinceCount() const
{
    int n = 0;
    for (const auto &entry : m_model.entries()) {
        n += static_cast<int>(entry.lines.size()) - entry.away;
    }
    return n;
}

int CueOriginsController::selectedTrackCount() const
{
    int n = 0;
    for (const auto &entry : m_model.entries()) {
        n += entry.selected > 0 ? 1 : 0;
    }
    return n;
}

void CueOriginsController::scan(const QString &rekordboxPath, const QString &enginePath)
{
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    attachSession();
    setErrorMessage({});
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    const QString stickRoot = QString::fromStdString(pathToGenericUtf8(pathFromUtf8(any.toStdString()).parent_path()));
    setScanProgress(0, 0, {});
    AsyncRequest<std::shared_ptr<const CueOriginsScan>>::Ending ending;
    ending.result = [this](std::shared_ptr<const CueOriginsScan> &&result) {
        m_result = std::move(result);
        // A new read: what was chosen of the last one is gone with it.
        clearSelection();
        domain::PlaylistNames playlists;
        for (const CueOriginsTrack &track : m_result->tracks) {
            if (track.away() > 0) {
                for (const CueOriginsRow &row : track.rows) {
                    for (const domain::PlaylistMembership &playlist : row.track.playlists) {
                        playlists.count(playlist);
                    }
                }
            }
        }
        std::map<QString, int> counts;
        for (const CueOriginsTrack &track : m_result->tracks) {
            if (track.away() == 0) {
                continue;
            }
            std::set<std::string> names;
            for (const CueOriginsRow &row : track.rows) {
                names.merge(playlists.named(row.track.playlists));
            }
            for (const std::string &name : names) {
                ++counts[QString::fromStdString(name)];
            }
        }
        m_playlistNames.clear();
        m_playlistTrackCounts.clear();
        for (const auto &[name, count] : counts) {
            m_playlistNames << name;
            m_playlistTrackCounts.insert(name, count);
        }
        if (!m_playlistName.isEmpty() && !counts.count(m_playlistName)) {
            m_playlistName.clear();
        }
        emit scanChanged();
        relist();
    };
    ending.error = [this](const QString &message) {
        setErrorMessage(QStringLiteral("Could not read where the cue points were first: %1").arg(message));
    };
    ending.cancelled = [] {};
    auto reporter = makeReporter();
    const QString only = m_onlyFilePath;
    m_scan.restart(QStringLiteral("cue-origins:") + any + QLatin1Char('|') + only, stickRoot,
                   [rekordboxPath, enginePath, only, reporter](application::CancellationToken cancel) {
                       return scanCueOrigins(rekordboxPath, enginePath, only, *reporter, cancel);
                   },
                   std::move(ending));
}

std::shared_ptr<QtProgressReporter> CueOriginsController::makeReporter()
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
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

void CueOriginsController::setScanProgress(int current, int total, const QString &label)
{
    if (m_scanCurrent == current && m_scanTotal == total && m_scanLabel == label) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    m_scanLabel = label;
    emit scanProgressChanged();
}

void CueOriginsController::cancelScan()
{
    m_scan.cancel();
}

void CueOriginsController::setLineSelected(int row, const QString &lineId, bool selected)
{
    if (row < 0 || row >= m_model.count() || !m_staged.isEmpty()) {
        return;
    }
    const auto &entry = m_model.entries()[static_cast<std::size_t>(row)];
    bool known = false;
    for (const QVariant &line : entry.lines) {
        const QVariantMap map = line.toMap();
        known = known || (map.value(QStringLiteral("id")).toString() == lineId
                          && map.value(QStringLiteral("standing")).toString() == QStringLiteral("away")
                          && (!selected || map.value(QStringLiteral("sure")).toBool()));
    }
    if (!known) {
        return;  // moved on a player since: never put back
    }
    if (selected) {
        m_selected.insert(lineId);
    } else {
        deselect(lineId);
    }
    m_model.update(row, entryFor(entry.track));
    emit listChanged();
}

void CueOriginsController::setLineLook(int row, const QString &lineId, const QString &what, bool on)
{
    if (row < 0 || row >= m_model.count() || !m_staged.isEmpty()) {
        return;
    }
    const bool name = what == QStringLiteral("name");
    const auto &entry = m_model.entries()[static_cast<std::size_t>(row)];
    for (const QVariant &line : entry.lines) {
        const QVariantMap map = line.toMap();
        if (map.value(QStringLiteral("id")).toString() != lineId
            || map.value(name ? QStringLiteral("alsoName") : QStringLiteral("alsoColour")).toString().isEmpty()) {
            continue;
        }
        QSet<QString> &also = name ? m_alsoName : m_alsoColour;
        if (on) {
            also.insert(lineId);
            m_selected.insert(lineId);
        } else {
            also.remove(lineId);
            if (!map.value(QStringLiteral("sure")).toBool() && !m_alsoName.contains(lineId)
                && !m_alsoColour.contains(lineId)) {
                m_selected.remove(lineId);
            }
        }
        m_model.update(row, entryFor(entry.track));
        emit listChanged();
        return;
    }
}

void CueOriginsController::deselect(const QString &lineId)
{
    m_selected.remove(lineId);
    m_alsoName.remove(lineId);
    m_alsoColour.remove(lineId);
}

void CueOriginsController::clearSelection()
{
    m_selected.clear();
    m_alsoName.clear();
    m_alsoColour.clear();
}

void CueOriginsController::setTrackSelected(int row, bool selected)
{
    if (row < 0 || row >= m_model.count() || !m_staged.isEmpty()) {
        return;
    }
    const auto &entry = m_model.entries()[static_cast<std::size_t>(row)];
    for (const QVariant &line : entry.lines) {
        const QVariantMap map = line.toMap();
        if (map.value(QStringLiteral("standing")).toString() != QStringLiteral("away")
            || (selected && !map.value(QStringLiteral("sure")).toBool())) {
            continue;
        }
        if (selected) {
            m_selected.insert(map.value(QStringLiteral("id")).toString());
        } else {
            deselect(map.value(QStringLiteral("id")).toString());
        }
    }
    m_model.update(row, entryFor(entry.track));
    emit listChanged();
}

void CueOriginsController::selectAll(bool selected)
{
    if (!m_staged.isEmpty()) {
        return;
    }
    if (!selected) {
        clearSelection();
    }
    for (int row = 0; row < m_model.count(); ++row) {
        const auto &entry = m_model.entries()[static_cast<std::size_t>(row)];
        for (const QVariant &line : entry.lines) {
            const QVariantMap map = line.toMap();
            if (selected && map.value(QStringLiteral("standing")).toString() == QStringLiteral("away")
                && map.value(QStringLiteral("sure")).toBool()) {
                m_selected.insert(map.value(QStringLiteral("id")).toString());
            }
        }
    }
    relist();
}

void CueOriginsController::attachSession()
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
    connect(m_session, &LibraryEditSession::stateChanged, this, &CueOriginsController::writingChanged);
    connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
        if (m_stagedChangeIds.removeAll(changeId) > 0) {
            m_rescanAfterSave = true;
        }
        // A save undone moves the cue points back where it found them.
        if (changeId == QStringLiteral("undo:last-save")) {
            m_rescanAfterSave = true;
        }
    });
    connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &) {
        // What is still staged (the save stopped before it) stays staged.
        if (m_stagedChangeIds.isEmpty()) {
            m_staged.clear();
        }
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
            m_stagedChangeIds.clear();
            relist();
        }
    });
}

void CueOriginsController::stage()
{
    setErrorMessage({});
    if (m_selected.isEmpty() || !m_result || !m_staged.isEmpty()) {
        return;
    }
    attachSession();
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
        return;
    }
    if (m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return;
    }
    std::vector<std::unique_ptr<PendingChange>> changes;
    QStringList ids;
    QSet<QString> tracks;
    for (const auto &entry : m_model.entries()) {
        const CueOriginsTrack &track = m_model.trackOf(entry);
        for (std::size_t r = 0; r < track.rows.size(); ++r) {
            const CueOriginsRow &row = track.rows[r];
            const auto chosen = [&](std::size_t line) { return m_selected.contains(lineIdOf(track.key, r, line)); };
            const auto also = [&](std::size_t line) {
                const QString id = lineIdOf(track.key, r, line);
                return domain::CueOriginLook{m_alsoName.contains(id), m_alsoColour.contains(id)};
            };
            const domain::CueOriginsRestore restored = domain::restoredCues(track.record, row.library, row.now, chosen, also);
            if (restored.restored == 0) {
                continue;
            }
            ids << PutBackCuesChange::idFor(row.track);
            changes.push_back(std::make_unique<PutBackCuesChange>(row.path, row.track, restored.cues, row.gridShiftMs,
                                                                  restored.restored));
            tracks.insert(QString::fromStdString(track.key));
        }
    }
    if (changes.empty()) {
        return;
    }
    // All or none: the session says why it refused (another page's edits
    // are staged).
    if (!m_session->stageAll(std::move(changes))) {
        return;
    }
    m_staged = tracks;
    m_stagedChangeIds = ids;
    relist();
}

void CueOriginsController::unstage()
{
    if (m_session && !m_stagedChangeIds.isEmpty()) {
        m_session->unstageAll(m_stagedChangeIds);
    }
    m_staged.clear();
    m_stagedChangeIds.clear();
    relist();
}

QVariantMap CueOriginsController::catalogPathsBeside(const QString &libraryPath)
{
    QVariantMap paths{{QStringLiteral("rekordboxPath"), QString()}, {QStringLiteral("enginePath"), QString()}};
    if (libraryPath.isEmpty()) {
        return paths;
    }
    const fs::path stick = pathFromUtf8(libraryPath.toStdString()).parent_path();
    std::error_code ec;
    if (fs::is_directory(stick / "PIONEER", ec)) {
        paths.insert(QStringLiteral("rekordboxPath"), QString::fromStdString(pathToGenericUtf8(stick / "PIONEER")));
    }
    if (fs::is_directory(stick / "Engine Library", ec)) {
        paths.insert(QStringLiteral("enginePath"), QString::fromStdString(pathToGenericUtf8(stick / "Engine Library")));
    }
    return paths;
}

}  // namespace seabass::gui
