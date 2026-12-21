// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/seabass_paths.hpp"

#include "gui/unread_cues_text.hpp"
#include "gui/unsupported_schema.hpp"

#include "gui/stick_path.hpp"
#include "gui/detached_write.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "cleanup_controller.hpp"

#include <QDebug>
#include <QDir>
#include <QDateTime>
#include <QStringList>
#include <QTimeZone>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <set>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "application/use_cases/real_file_sizes.hpp"
#include "application/ports/cue_writer.hpp"
#include "application/ports/library_cleanup_writer.hpp"
#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/junk_cue.hpp"
#include "domain/matching_policy.hpp"
#include "domain/track_scope.hpp"
#include "gui/cancellable_audio_probe.hpp"
#include "application/use_cases/measure_duplicate_cue_shifts.hpp"
#include "gui/cue_shift_text.hpp"
#include "infrastructure/audio/alignment_probe_factory.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/audio/silence_probe_factory.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/local_file_url.hpp"
#include "gui/stick_catalogs.hpp"
#include "gui/onelibrary_cue_writer_adapter.hpp"
#include "application/phased_progress.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/pending_deletion_resolver.hpp"
#include "infrastructure/cleanup/stray_file_scan.hpp"
#include "infrastructure/engine/libdjinterop_engine_cleanup_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cleanup_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/remove_unused_files_change.hpp"
#include "gui/playlist_scope.hpp"
#include "gui/qt_path.hpp"
#include "application/use_cases/fill_file_sizes.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// Mirrors cli/main.cpp's humanSize() exactly, see duplicates_controller
// .cpp's identical copy for why this is duplicated per composition root
// rather than shared.
QString humanSize(std::uint64_t bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        unit++;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]);
    return QString::fromUtf8(buf);
}

// True when this copy is a stray file the planner refused to delete.
bool isHeldBackStray(const domain::DuplicateCleanupPlan &plan, const domain::Track &t)
{
    return std::any_of(plan.unreferencedFilesHeldBack.begin(), plan.unreferencedFilesHeldBack.end(),
                        [&t](const domain::Track &h) { return h.sourceId == t.sourceId; });
}

// Held-back stray files are deliberately not counted: they are listed
// in toRemove like any other non-survivor, but the planner refuses to
// delete them, so counting their bytes would promise space the page will
// never free. See DuplicateCleanupPlan::unreferencedFilesHeldBack.
std::uint64_t wastedBytes(const domain::DuplicateCleanupPlan &plan)
{
    std::uint64_t total = 0;
    for (const auto &t : plan.toRemove) {
        if (!isHeldBackStray(plan, t)) {
            total += t.fileSizeBytes;
        }
    }
    return total;
}

// side/artworkPath/cues added so this can feed TrackWaveformCard
// directly (same shape trackToMap() produces elsewhere in this app) --
// deliberately no "waveform" field, see TrackWaveformCard.qml's own
// comment: that's fetched on demand by QML, not precomputed here.
//
// `shownPath` is how the page names this copy: see shownPaths().
QVariantMap trackSummary(const domain::Track &t, const QString &shownPath = {})
{
    QVariantMap m;
    m["side"] = QString::fromStdString(t.format);
    // Not derived from side == "disk" in QML: this decides whether the
    // row is about deleting a file or dropping a database row.
    m["isUnreferenced"] = t.isUnreferenced;
    m["sourceId"] = QString::fromStdString(t.sourceId);
    m["title"] = QString::fromStdString(t.title);
    m["artist"] = QString::fromStdString(t.artist);
    m["filePath"] = QString::fromStdString(t.filePath);
    m["shownPath"] = shownPath;
    // A file URL, as every map the player loads from carries it: the
    // player bar resolves a bare path against its qrc: base.
    m["artworkPath"] = toLocalFileUrl(t.artworkPath);
    m["bitrate"] = t.bitrate;
    m["durationMs"] = t.durationSeconds * 1000.0;
    m["sizeBytes"] = static_cast<qulonglong>(t.fileSizeBytes);
    m["sizeHuman"] = humanSize(t.fileSizeBytes);

    QVariantList cues;
    for (const auto &c : t.cues) {
        QVariantMap cueMap;
        cueMap["kind"] = c.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("hot") : QStringLiteral("memory");
        cueMap["hotCueNumber"] = c.hotCueNumber;
        cueMap["positionMs"] = c.positionMs;
        cueMap["color"] = QString::fromStdString(c.color);
        cues << cueMap;
    }
    m["cues"] = cues;

    // Distinct names, as the planner counts them when it breaks a tie on
    // playlists: the page must show the number the choice was made on.
    QStringList playlists;
    for (const auto &membership : t.playlists) {
        const QString name = QString::fromStdString(membership.name);
        if (!playlists.contains(name)) {
            playlists << name;
        }
    }
    m["playlists"] = playlists;
    return m;
}

// How the page names each copy of a group, survivor first and then
// toRemove in order: the fewest trailing path components that no other
// copy in the group shares. Usually just the file name ("d01.mp3" next
// to "d01-1.mp3"); a folder is added only when two copies share a name.
// The copies are byte-identical often enough that nothing else on the
// page tells them apart, and the whole path does not fit a row.
QStringList shownPaths(const domain::DuplicateCleanupPlan &plan)
{
    std::vector<QStringList> parts;
    auto add = [&parts](const domain::Track &t) {
        parts.push_back(QDir::fromNativeSeparators(QString::fromStdString(t.filePath)).split(QLatin1Char('/'), Qt::SkipEmptyParts));  // path-ok: the parts of a track's file path
    };
    add(plan.survivor);
    for (const auto &t : plan.toRemove) {
        add(t);
    }
    auto tail = [](const QStringList &p, qsizetype n) { return p.mid(std::max<qsizetype>(0, p.size() - n)).join(QLatin1Char('/')); };

    QStringList shown;
    for (size_t i = 0; i < parts.size(); ++i) {
        qsizetype n = 1;
        for (; n < parts[i].size(); ++n) {
            bool shared = false;
            for (size_t j = 0; j < parts.size() && !shared; ++j) {
                shared = j != i && tail(parts[j], n) == tail(parts[i], n);
            }
            if (!shared) {
                break;
            }
        }
        shown << tail(parts[i], n);
    }
    return shown;
}

// One sentence on why the survivor was kept over the next-best copy.
// "Same bitrate, length and size" rather than "identical": the planner
// compared those, not the audio, and the page must not claim more.
QString survivorReason(const domain::DuplicateCleanupPlan &plan)
{
    const QString same = plan.survivor.bitrate > 0 ? QStringLiteral("Same bitrate, length and size")
                                                   : QStringLiteral("Same length and size");
    switch (plan.survivorChosenBy) {
    case domain::SurvivorRule::OnlyCopy:
        return {};
    case domain::SurvivorRule::OnlyCatalogued:
        return QStringLiteral("Keeps the only copy a catalog lists.");
    case domain::SurvivorRule::Bitrate:
        return QStringLiteral("Keeps the copy with the higher bitrate.");
    case domain::SurvivorRule::Duration:
        return QStringLiteral("Keeps the longer copy.");
    case domain::SurvivorRule::FileSize:
        return plan.survivor.bitrate > 0 ? QStringLiteral("Same bitrate and length; keeps the larger file.")
                                         : QStringLiteral("Same length; keeps the larger file.");
    case domain::SurvivorRule::MorePlaylists:
        return same + QStringLiteral("; keeps the copy in more playlists.");
    case domain::SurvivorRule::ShorterPath:
        return same + QStringLiteral(", in as many playlists; keeps the copy with the shorter path.");
    case domain::SurvivorRule::PathOrder:
        return same + QStringLiteral(", in as many playlists; keeps the copy whose path sorts first.");
    case domain::SurvivorRule::Unbroken:
        return same + QStringLiteral("; nothing tells them apart, so keeps the first one listed.");
    case domain::SurvivorRule::Mixed:
        return QStringLiteral("The copies differ in more than one way; each removed copy says why.");
    case domain::SurvivorRule::NotDirectly:
        return QStringLiteral("No single rule puts the kept copy ahead of the others; compare them before including this group.");
    }
    return {};
}

// Why one copy goes, beside it -- only when the group's sentence above
// cannot say it for every copy at once (SurvivorRule::Mixed). Said of
// the copy being removed, which is the one the row names.
QString removedReason(const domain::DuplicateCleanupPlan &plan, size_t i)
{
    if (plan.survivorChosenBy != domain::SurvivorRule::Mixed || i >= plan.removedBy.size()) {
        return {};
    }
    switch (plan.removedBy[i]) {
    case domain::SurvivorRule::OnlyCatalogued:
        return QStringLiteral("no catalog lists it");
    case domain::SurvivorRule::Bitrate:
        return QStringLiteral("lower bitrate");
    case domain::SurvivorRule::Duration:
        return QStringLiteral("shorter");
    case domain::SurvivorRule::FileSize:
        return QStringLiteral("smaller file");
    case domain::SurvivorRule::MorePlaylists:
        return QStringLiteral("same audio, in fewer playlists");
    case domain::SurvivorRule::ShorterPath:
        return QStringLiteral("same audio, longer path");
    case domain::SurvivorRule::PathOrder:
        return QStringLiteral("same audio, path sorts later");
    case domain::SurvivorRule::Unbroken:
        return QStringLiteral("nothing tells it apart");
    case domain::SurvivorRule::NotDirectly:
        return QStringLiteral("not worse than the kept copy by any single rule");
    case domain::SurvivorRule::OnlyCopy:
    case domain::SurvivorRule::Mixed:
        break;
    }
    return {};
}

// "These copies are in different formats (FLAC and MP3). ..." for a
// group whose copies mix file formats; empty otherwise.
QString mixedFormatsNote(const domain::DuplicateCleanupPlan &plan)
{
    if (!plan.mixedFormats) {
        return {};
    }
    QStringList names;
    for (const auto &format : plan.fileFormats) {
        names << QString::fromStdString(format);
    }
    const QString last = names.takeLast();
    const QString listed = names.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last;
    return QStringLiteral("These copies are in different formats (%1). You may be keeping both on purpose, for "
                          "players that cannot read one of them.")
        .arg(listed);
}

// What lining the copies up measured, a sentence for each removed copy it
// has something to say about, named as the page names it (shownPaths()).
QString alignmentNote(const domain::DuplicateCleanupPlan &plan)
{
    QStringList lines;
    const QStringList shown = shownPaths(plan);
    for (size_t i = 0; i < plan.toRemove.size() && i < plan.removedShiftMs.size(); ++i) {
        const QString name = shown.value(static_cast<qsizetype>(i) + 1);
        const QString copy = name.isEmpty() ? QStringLiteral("A copy being removed") : QStringLiteral("\"%1\"").arg(name);
        const std::optional<double> shift = plan.removedShiftMs[i];
        if (!shift) {
            // Only worth a line when it costs something: a copy with no
            // cues of its own loses nothing by not being lined up.
            if (!domain::withoutJunkCues(plan.toRemove[i].cues).empty()) {
                lines << QStringLiteral("%1 could not be lined up with the copy kept, so its cues are not merged.")
                             .arg(copy);
            }
            continue;
        }
        // removedShiftMs is what to add to this copy's cues to put them on
        // the survivor: the survivor's sound is that much later, so this
        // copy's is that much earlier.
        if (*shift != 0.0 && !plan.toRemove[i].cues.empty()) {
            lines << shiftSentence(copy, QStringLiteral("the copy kept"), -*shift);
        }
    }
    if (plan.cuesLeftOut > 0) {
        lines << QStringLiteral("%1 cue(s) of a copy being removed would land outside the copy kept once moved "
                                "onto it, and are lost if this group is cleaned up.")
                     .arg(plan.cuesLeftOut);
    }
    return lines.join(QLatin1Char('\n'));
}

}  // namespace

CleanupPlanListModel::CleanupPlanListModel(QObject *parent) : QAbstractListModel(parent) {}

int CleanupPlanListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_visibleIndices.size());
}

QVariant CleanupPlanListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_visibleIndices.size()) {
        return {};
    }
    size_t realIndex = m_visibleIndices[static_cast<size_t>(index.row())];
    const auto &plan = m_plans[realIndex];
    switch (role) {
    case SurvivorRole:
        return trackSummary(plan.survivor, shownPaths(plan).value(0));
    case ToRemoveRole: {
        QVariantList result;
        const QStringList shown = shownPaths(plan);
        for (size_t i = 0; i < plan.toRemove.size(); ++i) {
            const auto &t = plan.toRemove[i];
            QVariantMap summary = trackSummary(t, shown.value(static_cast<qsizetype>(i) + 1));
            summary["removedReason"] = removedReason(plan, i);
            // Per copy, because the page shows one card each and the
            // three outcomes are genuinely different: a row dropped, a
            // file listed for deletion, or a file left alone.
            summary["heldBack"] = isHeldBackStray(plan, t);
            result << summary;
        }
        return result;
    }
    case DiffersRole:
        return plan.differs;
    case HasUnpreservableDataAtRiskRole:
        return plan.hasUnpreservableDataAtRisk;
    case UnreferencedCountRole:
        return static_cast<int>(plan.unreferencedFilesToDelete.size());
    case UnreferencedHeldBackCountRole:
        return static_cast<int>(plan.unreferencedFilesHeldBack.size());
    case WastedBytesHumanRole:
        return humanSize(wastedBytes(plan));
    case NewCueCountRole:
        // Per catalog, like the writes: the union comparison this used to
        // do reports 0 for a group whose cue is missing from one
        // catalog's row and present in another's, which is the number
        // someone reads before deciding to include it.
        return domain::cuesPreservedBy(plan);
    case IncludedRole:
        return bool(m_included[realIndex]);
    case StagedRole:
        return realIndex < m_stagedDescriptions.size() && !m_stagedDescriptions[realIndex].isEmpty();
    case SurvivorReasonRole:
        return survivorReason(plan);
    case StagedDescriptionRole:
        return realIndex < m_stagedDescriptions.size() ? m_stagedDescriptions[realIndex] : QString();
    case CuesOnUnalignedCopyRole:
        return plan.hasCuesOnUnalignedCopy;
    case CuesLeftOutRole:
        return plan.cuesLeftOut;
    case MixedFormatsRole:
        return plan.mixedFormats;
    case MixedFormatsNoteRole:
        return mixedFormatsNote(plan);
    case AlignmentNoteRole:
        return alignmentNote(plan);
    default:
        return {};
    }
}

bool CleanupPlanListModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_visibleIndices.size()) {
        return false;
    }
    if (role != IncludedRole) {
        return false;
    }
    m_included[m_visibleIndices[static_cast<size_t>(index.row())]] = value.toBool();
    emit dataChanged(index, index, {IncludedRole});
    return true;
}

QHash<int, QByteArray> CleanupPlanListModel::roleNames() const
{
    return {
        {SurvivorRole, "survivor"},
        {ToRemoveRole, "toRemove"},
        {DiffersRole, "differs"},
        {HasUnpreservableDataAtRiskRole, "hasUnpreservableDataAtRisk"},
        {UnreferencedCountRole, "unreferencedCount"},
        {UnreferencedHeldBackCountRole, "unreferencedHeldBackCount"},
        {WastedBytesHumanRole, "wastedBytesHuman"},
        {NewCueCountRole, "newCueCount"},
        {IncludedRole, "included"},
        {StagedRole, "staged"},
        {StagedDescriptionRole, "stagedDescription"},
        {SurvivorReasonRole, "survivorReason"},
        {CuesOnUnalignedCopyRole, "hasCuesOnUnalignedCopy"},
        {CuesLeftOutRole, "cuesLeftOut"},
        {MixedFormatsRole, "mixedFormats"},
        {MixedFormatsNoteRole, "mixedFormatsNote"},
        {AlignmentNoteRole, "alignmentNote"},
    };
}

bool CleanupPlanListModel::rowTabbable(int row) const
{
    if (row < 0 || static_cast<size_t>(row) >= m_visibleIndices.size()) {
        return false;
    }
    const size_t realIndex = m_visibleIndices[static_cast<size_t>(row)];
    // An unstaged row has its Stage control and can take the keyboard; a
    // staged row has no Stage control until it is unstaged.
    return !(realIndex < m_stagedDescriptions.size() && !m_stagedDescriptions[realIndex].isEmpty());
}

void CleanupPlanListModel::setPlans(std::vector<domain::DuplicateCleanupPlan> plans)
{
    beginResetModel();
    m_plans = std::move(plans);
    m_included.assign(m_plans.size(), true);
    m_stagedDescriptions.assign(m_plans.size(), QString());
    for (size_t i = 0; i < m_plans.size(); ++i) {
        // Groups where quality and length disagree, where a copy
        // carries real rating/comment/play-count/last-played data that
        // would be silently lost, where a copy's cues could not be lined
        // up with the survivor and so would be lost, or whose copies are
        // in different file formats, or where cues would land off the copy
        // kept once moved onto it, default to excluded -- see
        // DuplicateCleanupPlan::differs, ::hasUnpreservableDataAtRisk,
        // ::hasCuesOnUnalignedCopy, ::cuesLeftOut and ::mixedFormats' own doc comments
        // (deliberately separate flags/reasons).
        m_included[i] = !m_plans[i].differs && !m_plans[i].hasUnpreservableDataAtRisk
            && !m_plans[i].hasCuesOnUnalignedCopy && m_plans[i].cuesLeftOut == 0 && !m_plans[i].mixedFormats;
    }
    m_visibleIndices.resize(m_plans.size());
    for (size_t i = 0; i < m_plans.size(); ++i) {
        m_visibleIndices[i] = i;
    }
    endResetModel();
}

bool CleanupPlanListModel::included(size_t index) const
{
    return index < m_included.size() && m_included[index];
}

void CleanupPlanListModel::setAllIncluded(bool included)
{
    if (m_visibleIndices.empty()) {
        return;
    }
    for (size_t realIndex : m_visibleIndices) {
        m_included[realIndex] = included;
    }
    emit dataChanged(index(0), index(static_cast<int>(m_visibleIndices.size()) - 1), {IncludedRole});
}

int CleanupPlanListModel::includedCount() const
{
    return static_cast<int>(std::count(m_included.begin(), m_included.end(), true));
}

bool CleanupPlanListModel::isVisible(size_t index) const
{
    return std::find(m_visibleIndices.begin(), m_visibleIndices.end(), index) != m_visibleIndices.end();
}

int CleanupPlanListModel::includedVisibleCount() const
{
    return static_cast<int>(std::count_if(m_visibleIndices.begin(), m_visibleIndices.end(),
                                          [this](size_t index) { return included(index); }));
}

namespace
{
bool matchesQuery(const domain::Track &t, const QString &query)
{
    return QString::fromStdString(t.title).contains(query, Qt::CaseInsensitive) ||
           QString::fromStdString(t.artist).contains(query, Qt::CaseInsensitive);
}
}  // namespace

void CleanupPlanListModel::setFilter(const QString &query)
{
    beginResetModel();
    m_visibleIndices.clear();
    for (size_t i = 0; i < m_plans.size(); ++i) {
        if (query.isEmpty() || matchesQuery(m_plans[i].survivor, query) ||
            std::any_of(m_plans[i].toRemove.begin(), m_plans[i].toRemove.end(),
                        [&query](const domain::Track &t) { return matchesQuery(t, query); })) {
            m_visibleIndices.push_back(i);
        }
    }
    endResetModel();
}

void CleanupPlanListModel::removePlansAt(std::vector<int> indices)
{
    // Descending order: removing from m_plans/m_included at a higher
    // index first never disturbs the position of a not-yet-processed
    // lower index.
    std::sort(indices.rbegin(), indices.rend());
    for (int idx : indices) {
        if (idx < 0 || static_cast<size_t>(idx) >= m_plans.size()) {
            continue;
        }
        size_t rawIndex = static_cast<size_t>(idx);
        auto it = std::find(m_visibleIndices.begin(), m_visibleIndices.end(), rawIndex);
        bool wasVisible = it != m_visibleIndices.end();
        int visibleRow = wasVisible ? static_cast<int>(std::distance(m_visibleIndices.begin(), it)) : -1;

        if (wasVisible) {
            beginRemoveRows(QModelIndex(), visibleRow, visibleRow);
        }
        m_plans.erase(m_plans.begin() + idx);
        m_included.erase(m_included.begin() + idx);
        m_stagedDescriptions.erase(m_stagedDescriptions.begin() + idx);
        if (wasVisible) {
            m_visibleIndices.erase(m_visibleIndices.begin() + visibleRow);
        }
        // Every other visible-index entry pointing past the just-
        // removed raw index needs to shift down by one to stay valid,
        // whether or not the removed one was itself currently visible.
        for (auto &visIdx : m_visibleIndices) {
            if (visIdx > rawIndex) {
                visIdx--;
            }
        }
        if (wasVisible) {
            endRemoveRows();
        }
    }
}

int CleanupPlanListModel::rawIndexForRow(int row) const
{
    if (row < 0 || static_cast<size_t>(row) >= m_visibleIndices.size()) {
        return -1;
    }
    return static_cast<int>(m_visibleIndices[static_cast<size_t>(row)]);
}

void CleanupPlanListModel::setStaged(size_t rawIndex, bool staged, const QString &description)
{
    if (rawIndex >= m_plans.size()) {
        return;
    }
    m_stagedDescriptions[rawIndex] = staged ? description : QString();
    auto it = std::find(m_visibleIndices.begin(), m_visibleIndices.end(), rawIndex);
    if (it != m_visibleIndices.end()) {
        int row = static_cast<int>(std::distance(m_visibleIndices.begin(), it));
        emit dataChanged(index(row), index(row), {StagedRole, StagedDescriptionRole});
    }
}

void CleanupPlanListModel::clearStaged()
{
    std::fill(m_stagedDescriptions.begin(), m_stagedDescriptions.end(), QString());
    if (!m_visibleIndices.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visibleIndices.size()) - 1), {StagedRole, StagedDescriptionRole});
    }
}

PendingDeletionListModel::PendingDeletionListModel(QObject *parent) : QAbstractListModel(parent) {}

int PendingDeletionListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_entries.size());
}

QVariant PendingDeletionListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_entries.size()) {
        return {};
    }
    const auto &entry = m_entries[static_cast<size_t>(index.row())];
    switch (role) {
    case FormatRole:
        return QString::fromStdString(entry.format);
    case TitleRole:
        return QString::fromStdString(entry.title);
    case ArtistRole:
        return QString::fromStdString(entry.artist);
    case FilePathRole:
        return QString::fromStdString(entry.filePath);
    case BackupIdRole:
        return QString::fromStdString(entry.backupId);
    case TimestampRole:
        return QString::fromStdString(entry.timestampUtc);
    case IncludedRole:
        return bool(m_included[static_cast<size_t>(index.row())]);
    case SizeHumanRole:
        return humanSize(entry.fileSizeBytes);
    default:
        return {};
    }
}

bool PendingDeletionListModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_entries.size()) {
        return false;
    }
    if (role != IncludedRole) {
        return false;
    }
    m_included[static_cast<size_t>(index.row())] = value.toBool();
    emit dataChanged(index, index, {IncludedRole});
    return true;
}

QHash<int, QByteArray> PendingDeletionListModel::roleNames() const
{
    return {
        {FormatRole, "format"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {FilePathRole, "filePath"},
        {BackupIdRole, "backupId"},
        {TimestampRole, "timestampUtc"},
        {IncludedRole, "included"},
        {SizeHumanRole, "sizeHuman"},
    };
}

void PendingDeletionListModel::setEntries(std::vector<infrastructure::cleanup::PendingDeletion> entries)
{
    beginResetModel();
    m_entries = std::move(entries);
    m_included.assign(m_entries.size(), true);
    endResetModel();
}

std::uint64_t PendingDeletionListModel::totalBytes() const
{
    std::uint64_t total = 0;
    for (const auto &entry : m_entries) {
        total += entry.fileSizeBytes;
    }
    return total;
}

std::uint64_t PendingDeletionListModel::includedBytes() const
{
    std::uint64_t total = 0;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (i < m_included.size() && m_included[i]) {
            total += m_entries[i].fileSizeBytes;
        }
    }
    return total;
}

std::vector<infrastructure::cleanup::PendingDeletion> PendingDeletionListModel::includedEntries() const
{
    std::vector<infrastructure::cleanup::PendingDeletion> result;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_included[i]) {
            result.push_back(m_entries[i]);
        }
    }
    return result;
}

int PendingDeletionListModel::includedCount() const
{
    return static_cast<int>(std::count(m_included.begin(), m_included.end(), true));
}

void PendingDeletionListModel::setAllIncluded(bool included)
{
    if (m_included.empty()) {
        return;
    }
    m_included.assign(m_included.size(), included);
    emit dataChanged(index(0), index(static_cast<int>(m_included.size()) - 1), {IncludedRole});
}

namespace
{

// Runs entirely on a background thread (see CleanupController::
// deleteSelectedPendingFiles()). Re-scans the library fresh, never
// trusts the manifest alone, see resolvePendingDeletions()'s own doc
// comment, deletes every `selected` entry resolvePendingDeletions()
// confirms is genuinely orphaned, and clears exactly those from the
// pending-deletions manifest. Entries still referenced are left
// untouched on disk and in the manifest either way.
PendingDeletionApplyResult runDeletePendingTask(QString format, QString path,
                                                 std::vector<infrastructure::cleanup::PendingDeletion> selected,
                                                 std::shared_ptr<QtProgressReporter> reporter,
                                                 application::CancellationToken cancel)
{
    PendingDeletionApplyResult result;
    QString refusal = refuseIfDjSoftwareRunning();
    if (!refusal.isEmpty()) {
        result.errorMessage = refusal;
        return result;
    }
    try {
        fs::path stickRoot = pathFromQString(path).parent_path();
        // The same lock file every other writer takes (stick_locks.hpp),
        // not a spelling of its own: a CLI sync or a save from another
        // Seabass instance must contend with this deletion.
        infrastructure::backup::StickWriteLock lock(pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(
            infrastructure::backup::backupDirForStickRoot(pathToUtf8(stickRoot)))));
        infrastructure::cleanup::PendingDeletionManifest manifest(
            pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot)), pathToUtf8(stickRoot));
        infrastructure::logging::FileOperationLog log(pathToUtf8(infrastructure::paths::stickOperationLog(stickRoot)), pathToUtf8(stickRoot));

        // Every catalog on the stick, not just the one this page is
        // working in. The same audio file routinely lives in rekordbox,
        // Engine and OneLibrary at once, and a file orphaned by a
        // cleanup in one of them can still be played from the other two
        // -- deleting it on one catalog's say-so is unrecoverable.
        // One bar (#58): the catalog reads the cache still has to make,
        // then one unit per file to delete.
        const auto readUnits = plannedUnitsForAllStickCatalogs(path.toStdString(), cancel);
        application::PhasedProgress progress(*reporter, "Deleting files",
                                             readUnits ? *readUnits + selected.size() : 0);
        auto stickCatalogs = readAllStickCatalogs(path.toStdString(), progress, cancel);
        if (!stickCatalogs.failed.empty()) {
            result.errorMessage =
                QString("Can't safely delete: this stick has a %1 library that could not be read, so there is no "
                        "way to tell whether it still needs these files. Nothing was deleted.")
                    .arg(QString::fromStdString(stickCatalogs.failed.front()));
            return result;
        }

        const std::string deletionRoot = infrastructure::paths::stickRootForCatalogPath(path.toStdString());
        auto resolution = infrastructure::cleanup::resolvePendingDeletions(selected, stickCatalogs.catalogs, deletionRoot);
        for (const auto &entry : resolution.notOnThisStick) {
            log.record("cleanup: pending deletion is not on this stick, left alone -> " + entry.filePath);
        }
        result.total = static_cast<int>(resolution.safeToDelete.size());

        // The actual deletion (the one place in the app that
        // permanently destroys real audio file content) lives in
        // infrastructure/cleanup/pending_deletion_applier.cpp, Qt-free
        // and unit-tested there -- this just logs/formats its result.
        progress.start("Deleting files", resolution.safeToDelete.size());
        std::string manifestNotUpdated;
        auto outcomes = infrastructure::cleanup::applyPendingDeletions(
            resolution.safeToDelete, deletionRoot, manifest, cancel, [&progress](size_t done) { progress.tick(done); },
            &manifestNotUpdated);
        progress.finish();
        result.cancelled = cancel.cancelled() && outcomes.size() < resolution.safeToDelete.size();

        int deleted = 0;
        int failed = 0;
        using Status = infrastructure::cleanup::PendingDeletionOutcome::Status;
        for (const auto &outcome : outcomes) {
            switch (outcome.status) {
                case Status::AlreadyAbsent:
                    deleted++;
                    log.record("cleanup: pending deletion already absent from disk, clearing from manifest -> " +
                                outcome.entry.filePath);
                    break;
                case Status::Deleted:
                    deleted++;
                    // Names the backup for what it is. "deleted ...
                    // (backup <id>)" reads as "a copy of this file is in
                    // that backup", and no backup holds audio: the
                    // archives cover the library databases, and the file
                    // itself is gone for good, which is what the
                    // confirmation dialog says too.
                    log.record("cleanup: permanently deleted orphaned duplicate file -> " + outcome.entry.filePath
                                + " (no copy kept; backup " + outcome.entry.backupId
                                + " holds the library edit that orphaned it, not the file)");
                    break;
                case Status::Failed:
                    failed++;
                    log.record("cleanup: failed to delete orphaned duplicate file -> " + outcome.entry.filePath +
                                " (" + outcome.failureReason + ")");
                    break;
            }
        }

        result.deleted = deleted;
        result.failed = failed;
        // Said out loud rather than folded into the count: the files are
        // gone and the list of what was waiting still names them, so the
        // next pass will offer them again and find nothing there. Silence
        // here would read as a clean run.
        if (!manifestNotUpdated.empty()) {
            log.record("cleanup: files were deleted but " + manifestNotUpdated);
        }
        QStringList parts;
        parts << QString("deleted %1 file(s) from disk").arg(deleted);
        if (!resolution.stillReferenced.empty()) {
            parts << QString("%1 file(s) still referenced by a current track, left alone, not deleted")
                         .arg(static_cast<int>(resolution.stillReferenced.size()));
        }
        if (failed > 0) {
            parts << QString("%1 failed to delete").arg(failed);
        }
        result.statusMessage = parts.join("; ");
        if (!manifestNotUpdated.empty()) {
            // The counts go in front, not instead: the page shows the
            // error message OR the status message, never both, and
            // "still referenced, left alone" and "failed to delete" are
            // exactly what a person needs after a run that went partly
            // wrong.
            QString summary = result.statusMessage;
            if (!summary.isEmpty()) {
                summary[0] = summary[0].toUpper();
            }
            result.errorMessage = QString("%1. The list of files waiting to be deleted could not be updated, so "
                                          "they may be offered again on the next pass; nothing else was lost.")
                                      .arg(summary);
        }
    } catch (const application::OperationCancelled &) {
        // Stopped while the catalogs were counted or read: before any
        // file was touched.
        result.cancelled = true;
        result.statusMessage = QStringLiteral("Stopped. Nothing was deleted.");
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

// The backup directory of the stick whose catalog `path` is.
std::string backupDirForCatalog(const QString &path)
{
    return infrastructure::backup::backupDirForStickRoot(
        infrastructure::paths::stickRootForCatalogPath(path.toStdString()));
}

// What Undo Last Save could still use: the session's records, passed in
// from the GUI thread, and the ones an interrupted save's note names.
std::set<std::string> undoableIds(const std::string &backupDir, std::set<std::string> keep)
{
    for (const std::string &id : infrastructure::backup::interruptedSaveRecords(backupDir)) {
        keep.insert(id);
    }
    return keep;
}

// A record id starts with the UTC time it was made, "YYYYMMDDTHHMMSS",
// shown in local time. The id itself when it does not parse.
QString backupWhen(const QString &id)
{
    QDateTime when = QDateTime::fromString(id.left(15), QStringLiteral("yyyyMMdd'T'HHmmss"));
    if (!when.isValid()) {
        return id;
    }
    when.setTimeZone(QTimeZone::UTC);
    return when.toLocalTime().toString(QStringLiteral("d MMM yyyy, HH:mm"));
}

// Runs on a worker thread: a record's size is a walk of its directory,
// and over USB that is not something the window waits for.
StaleBackupsListResult runListStaleBackupsTask(std::string backupDir, std::set<std::string> keep, int generation)
{
    StaleBackupsListResult result;
    result.generation = generation;
    std::error_code ec;
    if (!fs::is_directory(pathFromUtf8(backupDir), ec)) {
        return result;
    }
    infrastructure::backup::FilesystemBackupStore store(backupDir);
    for (const auto &record : store.staleAutomaticRecords(undoableIds(backupDir, std::move(keep)))) {
        StaleBackup backup;
        backup.id = QString::fromStdString(record.id);
        backup.label = QString::fromStdString(record.label);
        backup.when = backupWhen(backup.id);
        backup.bytes = record.sizeBytes;
        result.backups.push_back(std::move(backup));
    }
    return result;
}

// Runs on a worker thread (see CleanupController::pruneStaleBackups()).
// `shown` is what the page listed and the user agreed to delete; of
// those, only the ones still stale now, with the interrupted-save note
// read again under the lock, are removed.
StaleBackupsPruneResult runPruneStaleBackupsTask(QString path, std::set<std::string> keep,
                                                 std::set<std::string> shown,
                                                 application::CancellationToken cancel)
{
    StaleBackupsPruneResult result;
    try {
        const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(path.toStdString());
        const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stickRoot);
        // The same lock every other writer takes: a save from another
        // Seabass makes and reads records in this folder.
        infrastructure::backup::StickWriteLock lock(
            pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(backupDir)));
        infrastructure::logging::FileOperationLog log(
            pathToUtf8(infrastructure::paths::stickOperationLog(pathFromUtf8(stickRoot))), stickRoot);
        infrastructure::backup::FilesystemBackupStore store(backupDir);

        std::vector<application::BackupRecord> stale;
        for (auto &record : store.staleAutomaticRecords(undoableIds(backupDir, std::move(keep)))) {
            if (shown.count(record.id) > 0) {
                stale.push_back(std::move(record));
            }
        }
        result.total = static_cast<int>(stale.size());
        for (const auto &record : stale) {  // oldest first
            if (cancel.cancelled()) {
                result.cancelled = true;
                break;
            }
            if (store.remove(record.id)) {
                result.removed++;
                log.record("cleanup: deleted backup from an earlier save, no longer needed for undo -> " + record.id);
            } else {
                result.failed++;
                log.record("cleanup: failed to delete backup from an earlier save -> " + record.id);
            }
        }
    } catch (const infrastructure::backup::StickBusyError &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

CleanupTaskResult runRescanTask(QString format, QString path, QString playlistName, QString searchQuery,
                                 std::shared_ptr<QtProgressReporter> reporter,
                                application::CancellationToken cancel)
{
    CleanupTaskResult result;
    try {
        // One bar (#58): every catalog on the stick the cache still has to
        // read. This page's own is among them, and is a cache hit by the
        // time readAllStickCatalogs() comes to it.
        // And lining up the copies' audio, counted in pairs nobody knows
        // until the grouping is done, so planned as a share
        // (application::cueShiftProgressUnits()).
        const auto readUnits = plannedUnitsForAllStickCatalogs(path.toStdString(), cancel);
        const size_t shiftUnits = application::cueShiftProgressUnits(readUnits.value_or(0));
        application::PhasedProgress progress(*reporter, "Looking for duplicates",
                                             readUnits ? *readUnits + shiftUnits : 0);
        std::vector<domain::Track> tracks =
            LibraryCatalogCache::instance().tracksFor(format.toStdString(), path.toStdString(), progress, cancel);

        // Streaming tracks (Engine/TIDAL) have no real local file.
        // Never let duplicate detection consider one, whether as
        // survivor or doomed. See domain::Track::streamingSource's own
        // doc comment for why.
        tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                     [](const domain::Track &t) { return !t.streamingSource.empty(); }),
                     tracks.end());

        // Audio files no catalog references join the same review, so a
        // stray copy of a track is deduplicated with the same survivor
        // and merge information in front of the DJ as every other copy,
        // rather than being met for the first time on the page that
        // deletes things. Which catalogs it was subtracted from is the
        // whole basis of the answer, so it comes back with it.
        //
        // Read against EVERY catalog on the stick, not the one this page
        // works in: a file rekordbox has forgotten can still be playable
        // from Engine, and on a real stick that difference was 307
        // files. See readAllStickCatalogs()'s own comment.
        auto stickCatalogs = readAllStickCatalogs(path.toStdString(), progress, cancel);

        // A file, not a row, is the unit of duplication: the same audio is
        // listed by rekordbox, Engine and OneLibrary at once, and removing
        // a copy means removing every catalog's row for it. Folding rows
        // into files here is what lets one save do that -- see
        // CleanupGroupChange::apply(), which writes each catalog the
        // collapsed file names.
        //
        // The decision, including the refusal to collapse when a catalog
        // could not be read, lives in collapseForCleanupScan() where it
        // can be tested. Before scoping and before the strays join, never
        // after: see collapseCatalogRows()'s header.
        {
            auto scanRows = application::collapseForCleanupScan(stickCatalogs.catalogs, stickCatalogs.failed,
                                                                 std::move(tracks));
            tracks = std::move(scanRows.rows);
            result.collapsedAcrossCatalogs = scanRows.collapsedAcrossCatalogs;
        }

        auto strays = infrastructure::cleanup::scanStrayFiles(
            pathToUtf8(pathFromQString(path).parent_path()), stickCatalogs.catalogs, stickCatalogs.failed, cancel);

        result.strays.filesFound = static_cast<int>(strays.filesFound);
        result.strays.bytesFound = static_cast<qulonglong>(strays.bytesFound);
        result.strays.unreadable = static_cast<int>(strays.unreadable);
        result.strays.walkIncomplete = strays.walkIncomplete;
        result.strays.pendingDeletionsUnreadable = strays.pendingDeletionsUnreadable;
        result.strays.probeAvailable = strays.metadataProbeAvailable;
        result.strays.usable = strays.usable;
        result.strays.refusal = QString::fromStdString(strays.refusal);
        for (const auto &name : strays.catalogsConsulted) {
            result.strays.catalogsConsulted << QString::fromStdString(name);
        }
        tracks.insert(tracks.end(), strays.tracks.begin(), strays.tracks.end());

        // Every playlist the unscoped library knows about, so the
        // picker still offers the others after one is chosen.
        {
            domain::PlaylistNames playlists;
            playlists.count(tracks);
            QVariantMap counts;
            listPlaylists(playlists, result.playlistNames, counts);
        }

        // Scope last, once the stray files are in: a playlist or a
        // search names tracks, and a stray copy of a scoped track has to
        // be reachable by the same name, or scoping would quietly hide
        // exactly the copies this page exists to find. Applied after the
        // list is whole, never to the catalogs on the way in -- see
        // collapseCatalogRows()'s header for why narrowing before the
        // parts of a file are together is the one order that breaks.
        if (!playlistName.isEmpty()) {
            domain::TrackScope scope = domain::TrackScope::playlist(playlistName.toStdString());
            scope.see(tracks);
            if (scope.ambiguous()) {
                result.playlistRefusal = ambiguousPlaylistText(playlistName, scope);
                return result;
            }
            tracks = domain::filterByScope(tracks, scope);
        }
        if (!searchQuery.isEmpty()) {
            tracks = domain::filterByScope(tracks, domain::TrackScope::search(searchQuery.toStdString()));
        }

        // What settles a pair whose stored lengths are close but not
        // close enough: decode both, find where the music actually
        // starts and stops, and compare that instead. Null when the
        // user left no window for it or this build has no decoder, in
        // which case the finder compares stored lengths alone exactly
        // as it always did. The cache lives on the stick, so a second
        // scan of the same stick decodes nothing.
        auto audioProbe = infrastructure::audio::makeAudioContentProbe(
            pathToUtf8(pathFromQString(path).parent_path()));
        result.audioComparisonUnavailable = audioProbe == nullptr
            && domain::MatchingPolicy::compareAudioSeconds() > domain::MatchingPolicy::exactMatchSeconds();
        // Decoding is the slowest thing in the scan, so Cancel has to
        // reach it; the finder itself takes no token. See
        // CancellableAudioContentProbe.
        CancellableAudioContentProbe cancellableProbe(audioProbe.get(), cancel);
        domain::AudioContentProbe *probeForFinder = audioProbe != nullptr ? &cancellableProbe : nullptr;

        std::vector<domain::DuplicateGroup> groups = domain::DuplicateTrackFinder::find(tracks, probeForFinder);
        if (audioProbe != nullptr) {
            result.filesAudioCompared = audioProbe->decodedCount();
            result.filesAudioUnreadable = audioProbe->failedCount();
            // Asked, and got nothing back for any of them: a decoder
            // that is linked in but did not load answers instantly and
            // would otherwise leave both counters at a shape that reads
            // as "nothing needed comparing".
            if (result.filesAudioCompared == 0 && result.filesAudioUnreadable > 0) {
                result.audioComparisonUnavailable = true;
            }
            // Explicit rather than left to the destructor, so a stick
            // that refuses the write is a thing the scan saw rather
            // than something that happens after it is over. Before the
            // lining up below, so a scan cancelled there keeps it.
            audioProbe->save();
        }

        // Every removed copy's cues are merged onto the survivor, and
        // copies of one song are often not sample-aligned: each group
        // with cues is lined up first. See domain/duplicate_cue_shift.hpp.
        {
            auto alignment = infrastructure::audio::makeAudioAlignmentProbe(
                pathToUtf8(pathFromQString(path).parent_path()));
            CancellableAudioAlignmentProbe cancellableAlignment(alignment.get(), cancel);
            application::measureDuplicateCueShifts(groups, &cancellableAlignment,
                                                   infrastructure::audio::cueTimelineOffsetMs, progress, shiftUnits,
                                                   cancel);
            result.pairsNotLinedUp = alignment->unknownCount();
            result.alignmentDecoding = infrastructure::audio::audioDecoding();
            // What was measured is kept for the next scan; a stick that
            // refuses the write costs only that.
            alignment->save();
        }

        std::vector<domain::DuplicateCleanupPlan> plans;
        for (const auto &group : groups) {
            // Removing a copy whose cues could not be read would lose them.
            const auto unread = std::find_if(group.tracks.begin(), group.tracks.end(),
                                             [](const domain::Track &t) { return t.cuesDamaged; });
            if (unread != group.tracks.end()) {
                result.unreadCues.push_back(*unread);
                continue;
            }
            auto plan = domain::DuplicateCleanupPlanner::plan(group);
            if (plan.toRemove.empty()) {
                continue;
            }
            // Not offered at all, rather than offered-but-unchecked like
            // `differs` and `hasUnpreservableDataAtRisk`. Those two are
            // judgement calls a DJ may overrule; this one has no correct
            // way to apply yet -- the doomed row lives in a catalog the
            // survivor has no row in, so removing it takes the recording
            // out of that catalog rather than deduplicating it. The
            // writer refuses these too, but by then the DJ has already
            // chosen them and the save fails; better never to offer.
            if (plan.wouldStrandAFormat) {
                ++result.groupsHeldBackStranding;
                // Named, not only counted: which group and which format,
                // so a count that differs between two machines (8 offered
                // on Windows, 9 on Linux, same stick, round 8) can be
                // traced to a row one of them did not read.
                for (const auto &doomed : plan.toRemove) {
                    for (const auto &row : doomed.catalogRows) {
                        const bool survivorHasIt =
                            std::any_of(plan.survivor.catalogRows.begin(), plan.survivor.catalogRows.end(),
                                        [&row](const domain::CatalogRowRef &s) { return s.format == row.format; });
                        if (!survivorHasIt) {
                            qInfo().noquote() << "Clean Up: not offering" << QString::fromStdString(plan.survivor.title)
                                              << "(" << QString::fromStdString(plan.survivor.artist) << "): copy"
                                              << QString::fromStdString(doomed.sourceId) << "has a row in"
                                              << QString::fromStdString(row.format) << "and the survivor"
                                              << QString::fromStdString(plan.survivor.sourceId) << "has none";
                        }
                    }
                }
                continue;
            }
            plans.push_back(std::move(plan));
        }
        result.plans = std::move(plans);

        // Sizes from the stick, not from a catalog. Two of the three
        // formats record no file size at all, so every "space saved"
        // figure derived from them was structurally zero -- the same
        // library reported 0 GB scanned one way and 6.35 GB scanned
        // another. Rewrites Track::fileSizeBytes on the copies these
        // plans would remove, which is what every figure the page shows
        // is derived from, so one correction makes all of them true.
        //
        // After planning on purpose: the planner weighs file size when
        // choosing a survivor, and giving it real numbers would change
        // which copy is kept. That is very likely an improvement and it
        // is not this change.
        result.sizes = application::measureRealFileSizes(result.plans);
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

// Runs entirely on a background thread (see CleanupController::
// planManualMerge()). Unlike runRescanTask(), never runs
// DuplicateTrackFinder. The two tracks are already a user-declared
// match, not something to (re-)detect. Re-scans fresh rather than
// trusting whatever ScanPage had in memory when the merge was requested,
// same "never trust stale data right before a mutating decision" stance
// every other write path in this codebase already takes.
CleanupTaskResult runManualMergeTask(QString format, QString path, QString sourceIdA, QString sourceIdB,
                                      std::shared_ptr<QtProgressReporter> reporter,
                                      application::CancellationToken cancel)
{
    CleanupTaskResult result;
    try {
        auto &cache = LibraryCatalogCache::instance();
        const auto readUnits =
            cache.plannedUnits(format.toStdString(), path.toStdString(), LibraryCatalogCache::Detail::Full, cancel);
        const size_t shiftUnits = application::cueShiftProgressUnits(readUnits.value_or(0));
        application::PhasedProgress progress(*reporter, "Reading the library",
                                             readUnits ? *readUnits + shiftUnits : 0);
        std::vector<domain::Track> tracks = cache.tracksFor(format.toStdString(), path.toStdString(), progress, cancel);

        std::string idA = sourceIdA.toStdString();
        std::string idB = sourceIdB.toStdString();
        const domain::Track *trackA = nullptr;
        const domain::Track *trackB = nullptr;
        for (const auto &t : tracks) {
            if (t.sourceId == idA) {
                trackA = &t;
            } else if (t.sourceId == idB) {
                trackB = &t;
            }
        }
        if (!trackA || !trackB) {
            result.errorMessage = "One or both tracks no longer exist in this library. Rescan and try again.";
            return result;
        }
        if (!trackA->streamingSource.empty() || !trackB->streamingSource.empty()) {
            result.errorMessage = "A streaming track (no local file) can't be merged.";
            return result;
        }
        if (trackA->cuesDamaged || trackB->cuesDamaged) {
            result.errorMessage = "The cues of one of these tracks could not be read, so they were left as they are.";
            return result;
        }

        // Declared the same song by a person, not by the finder, and
        // lined up all the same: the merge moves B's cues onto A or the
        // other way round, and the person said which tracks, not where
        // their sounds are.
        std::vector<domain::DuplicateGroup> groups(1);
        groups[0].tracks = {*trackA, *trackB};
        auto alignment = infrastructure::audio::makeAudioAlignmentProbe(
            pathToUtf8(pathFromQString(path).parent_path()));
        CancellableAudioAlignmentProbe cancellableAlignment(alignment.get(), cancel);
        application::measureDuplicateCueShifts(groups, &cancellableAlignment, infrastructure::audio::cueTimelineOffsetMs,
                                               progress, shiftUnits, cancel);
        result.pairsNotLinedUp = alignment->unknownCount();
        result.alignmentDecoding = infrastructure::audio::audioDecoding();
        alignment->save();
        result.plans = {domain::DuplicateCleanupPlanner::plan(groups[0])};
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromStdString(e.what()));
    }
    return result;
}

}  // namespace

CleanupController::~CleanupController()
{
    // There was no destructor: a page left mid-scan kept reading and
    // probing audio for nobody, and one left mid-delete (the stick-gone
    // dialog pops past the disabled Back button) never gave the library's
    // lock back. The scan is m_scan's to cancel. The delete is a write:
    // asked to stop between files, as its own Cancel does, and then
    // watched from the application, which gives the lock back when it
    // returns, rather than waited for here, where a delete stuck on a
    // stick that is gone would freeze the window.
    if (m_deleting) {
        m_pendingDeleteCancel.cancel();
        if (m_pruning) {
            finishWriteDetached(m_pruneWatcher.future(), m_writeHold.handOver());
        } else {
            finishWriteDetached(m_pendingWriteWatcher.future(), m_writeHold.handOver());
        }
    }
}

CleanupController::CleanupController(QObject *parent) : QObject(parent)
{
    connect(&m_pendingWriteWatcher, &QFutureWatcher<PendingDeletionApplyResult>::finished, this,
            &CleanupController::onDeletePendingFinished);
    connect(&m_pruneWatcher, &QFutureWatcher<StaleBackupsPruneResult>::finished, this,
            &CleanupController::onPruneFinished);
}

QString CleanupController::totalWastedBytesHuman() const
{
    return humanSize(static_cast<std::uint64_t>(totalWastedBytes()));
}

qlonglong CleanupController::totalWastedBytes() const
{
    std::uint64_t total = 0;
    for (const auto &plan : m_model.plans()) {
        total += wastedBytes(plan);
    }
    return static_cast<qlonglong>(total);
}

qlonglong CleanupController::includedWastedBytes() const
{
    std::uint64_t total = 0;
    const auto &plans = m_model.plans();
    for (size_t i = 0; i < plans.size(); ++i) {
        if (m_model.included(i)) {
            total += wastedBytes(plans[i]);
        }
    }
    return static_cast<qlonglong>(total);
}

namespace
{
// fs::space() on the stick the library lives on. Reported as 0/0 when it
// cannot be read, which the page treats as "unknown" -- a stick that is
// unplugged mid-scan must not render as a disk with nothing on it.
std::pair<qlonglong, qlonglong> stickSpace(const QString &libraryPath)
{
    if (libraryPath.isEmpty()) {
        return {0, 0};
    }
    std::error_code ec;
    const auto info = fs::space(pathFromQString(libraryPath), ec);
    if (ec || info.capacity == 0 || info.capacity == static_cast<std::uintmax_t>(-1)) {
        return {0, 0};
    }
    return {static_cast<qlonglong>(info.capacity), static_cast<qlonglong>(info.available)};
}
}  // namespace

qlonglong CleanupController::stickTotalBytes() const
{
    return stickSpace(m_path).first;
}

qlonglong CleanupController::stickFreeBytes() const
{
    return stickSpace(m_path).second;
}

void CleanupController::scan(const QString &format, const QString &path, const QString &playlistName,
                              const QString &searchQuery)
{
    m_format = format;
    m_path = path;
    m_pathStrongId = EditSessionRegistry::instance()->strongStickIdentityAt(EditSessionRegistry::instance()->mountPointForPath(path));
    m_playlistName = playlistName;
    m_searchQuery = searchQuery;
    attachSession();
    rescan();
}

bool CleanupController::hasOneLibrary(const QString &pioneerRoot) const
{
    return infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot.toStdString());
}

void CleanupController::loadPendingDeletionsOnly(const QString &format, const QString &path)
{
    m_format = format;
    m_path = path;
    m_pathStrongId = EditSessionRegistry::instance()->strongStickIdentityAt(EditSessionRegistry::instance()->mountPointForPath(path));
    attachSession();
    refreshPendingDeletions();  // which lists the stale backups too
}

void CleanupController::planManualMerge(const QString &format, const QString &path, const QString &sourceIdA,
                                         const QString &sourceIdB)
{
    if (m_deleting) {
        return;
    }
    // A plan for another pair supersedes one still being worked out: the
    // Resolve popup used to open on pair Y while the dropped request left
    // pair X's plan to land under Y's names. The same pair again is
    // answered by the plan being worked out, and changes nothing here.
    const QString key = QStringLiteral("merge\n%1\n%2\n%3\n%4").arg(format, path, sourceIdA, sourceIdB);
    if (m_scan.busy() && m_scan.key() == key) {
        return;
    }
    m_format = format;
    m_path = path;
    m_pathStrongId = EditSessionRegistry::instance()->strongStickIdentityAt(EditSessionRegistry::instance()->mountPointForPath(path));
    attachSession();
    setErrorMessage({});
    // Also cleared here (unlike rescan(), which never needs to): a
    // second merge in the same page session must not have the previous
    // one's leftover success message hide this new plan's own preview
    // (see ScanPage.qml's Repeater, gated on statusMessage being empty).
    setStatusMessage({});
    setScanProgress(0, 0);
    auto reporter = makeReporter(m_scan.speaksForNext());
    startScanRequest(key, false,
                     [format, path, sourceIdA, sourceIdB, reporter](application::CancellationToken cancel) {
                         return runManualMergeTask(format, path, sourceIdA, sourceIdB, reporter, cancel);
                     });
}

void CleanupController::rescan(bool restart)
{
    if (m_deleting) {
        // Reading while files are deleted would list what is about to
        // go. Asked for again once the write is over, never dropped.
        m_rescanAfterWrite = true;
        return;
    }
    const QString format = m_format;
    const QString path = m_path;
    const QString playlist = m_playlistName;
    const QString search = m_searchQuery;
    const QString key = QStringLiteral("scan\n%1\n%2\n%3\n%4").arg(format, path, playlist, search);
    // The same scope again is served by the scan running, whose progress
    // bar stays its own.
    if (!restart && m_scan.busy() && m_scan.key() == key) {
        return;
    }
    setErrorMessage({});
    setScanProgress(0, 0);
    auto reporter = makeReporter(m_scan.speaksForNext());
    startScanRequest(key, restart,
                     [format, path, playlist, search, reporter](application::CancellationToken cancel) {
                         return runRescanTask(format, path, playlist, search, reporter, cancel);
                     });
}

void CleanupController::startScanRequest(const QString &key, bool restart,
                                         AsyncRequest<CleanupTaskResult>::Work work)
{
    AsyncRequest<CleanupTaskResult>::Ending ending{
        [this](CleanupTaskResult &&result) { onRescanFinished(std::move(result)); },
        [this](const QString &message) { setErrorMessage(message); },
        [this]() { emit scanCancelled(); },
    };
    const QString stickRoot = stickRootOf(m_path);
    if (restart) {
        m_scan.restart(key, stickRoot, std::move(work), std::move(ending));
    } else {
        m_scan.start(key, stickRoot, std::move(work), std::move(ending));
    }
}

void CleanupController::cancelScan()
{
    if (scanCancellable()) {
        m_scan.cancel();
    }
}

void CleanupController::setIncluded(int index, bool included)
{
    m_model.setData(m_model.index(index), included, CleanupPlanListModel::IncludedRole);
    emit includedChanged();
}

void CleanupController::setAllIncluded(bool included)
{
    m_model.setAllIncluded(included);
    emit includedChanged();
}

void CleanupController::search(const QString &query)
{
    m_model.setFilter(query);
    // Which included groups are visible has changed, even though which are
    // included has not.
    emit includedChanged();
}

std::shared_ptr<QtProgressReporter> CleanupController::makeReporter(std::function<bool()> speaks)
{
    // Each reporter speaks for the request made right after it, and only
    // while that request (or the delete, which has no scan) is current.
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = std::move(speaks);
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &, int total) {
        if (current()) {
            setScanProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal);
        }
    });
    return reporter;
}

void CleanupController::onRescanFinished(CleanupTaskResult &&result)
{
    if (result.cancelled) {
        emit scanCancelled();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
        return;
    }

    m_strays = result.strays;
    m_playlistNames = result.playlistNames;
    // Said out loud, because it is the one part of a scan that costs
    // noticeable time and the only sign of it otherwise is the scan
    // taking longer. Empty when there was nothing in doubt, which is
    // the ordinary case and needs no line of its own.
    if (result.audioComparisonUnavailable) {
        m_audioComparisonNote = QStringLiteral(
            "No audio could be decoded here, so tracks whose lengths nearly agree were compared by "
            "their stored lengths alone.");
    } else if (result.filesAudioCompared > 0) {
        m_audioComparisonNote = QStringLiteral("Compared the audio of %1 file%2 whose stored lengths "
                                                "were close but not close enough to settle it.")
                                     .arg(result.filesAudioCompared)
                                     .arg(result.filesAudioCompared == 1 ? "" : "s");
        if (result.filesAudioUnreadable > 0) {
            // Never folded into the sentence above: a file that could
            // not be read was not compared, and a count that quietly
            // included it would be the thing this line exists to avoid.
            m_audioComparisonNote += QStringLiteral(" %1 more could not be read and was left ungrouped.")
                                          .arg(result.filesAudioUnreadable);
        }
    } else {
        m_audioComparisonNote.clear();
    }
    // Copies that could not be lined up are each said on their own group;
    // this says why when the reason is the build rather than the files.
    // Word for word what DuplicatesController says.
    const QString noDecoder = noDecoderSentence(result.alignmentDecoding);
    if (result.pairsNotLinedUp > 0 && !noDecoder.isEmpty()) {
        if (!m_audioComparisonNote.isEmpty()) {
            m_audioComparisonNote += QLatin1Char(' ');
        }
        m_audioComparisonNote += noDecoder;
    }
    if (!result.unreadCues.empty()) {
        if (!m_audioComparisonNote.isEmpty()) {
            m_audioComparisonNote += QLatin1Char(' ');
        }
        m_audioComparisonNote += unreadCuesText(result.unreadCues);
    }
    m_model.setPlans(std::move(result.plans));
    // Groups staged before this rescan keep their mark if they are still
    // listed (the change itself lives in the session).
    for (const auto &[survivorId, info] : m_stagedBySurvivor) {
        int index = indexOfSurvivor(survivorId);
        if (index >= 0) {
            m_model.setStaged(static_cast<size_t>(index), true, info.description);
        }
    }
    m_playlistRefusal = result.playlistRefusal;
    if (!result.playlistRefusal.isEmpty()) {
        setErrorMessage(result.playlistRefusal);
    }
    emit plansChanged();
    emit includedChanged();
    refreshPendingDeletions();
}

QVariantMap CleanupController::unreferencedFiles() const
{
    QVariantMap m;
    m["filesFound"] = m_strays.filesFound;
    m["bytesHuman"] = humanSize(m_strays.bytesFound);
    m["unreadable"] = m_strays.unreadable;
    m["catalogsConsulted"] = m_strays.catalogsConsulted;
    m["walkIncomplete"] = m_strays.walkIncomplete;
    m["pendingDeletionsUnreadable"] = m_strays.pendingDeletionsUnreadable;
    m["probeAvailable"] = m_strays.probeAvailable;
    m["usable"] = m_strays.usable;
    m["refusal"] = m_strays.refusal;
    return m;
}

// What stagePlan() and apply() say while a save runs: a clean-up that runs in
// the background (#387) is named, the other writes keep the general line.
QString CleanupController::writingRefusalText() const
{
    if (m_session && m_session->runningBackgroundTag() == QLatin1String("dedup")) {
        return QStringLiteral("Not staged: Seabass is cleaning up duplicates on this stick and does one clean-up at a "
                              "time. Stage more once it has finished.");
    }
    return QStringLiteral("A write is running. Stage more once it has finished.");
}

bool CleanupController::writing() const
{
    return m_writing || (m_session && m_session->writing());
}

bool CleanupController::canUndo() const
{
    return m_session && m_session->canUndo();
}

int CleanupController::indexOfSurvivor(const std::string &survivorSourceId) const
{
    const auto &plans = m_model.plans();
    for (size_t i = 0; i < plans.size(); ++i) {
        if (plans[i].survivor.sourceId == survivorSourceId) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void CleanupController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(m_path));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        m_session = session;
        // The session may have a save to undo already, one kept from a page
        // since left (#79): its own canUndoChanged went before this listened.
        emit canUndoChanged();
        if (m_session) {
            connect(m_session, &LibraryEditSession::stateChanged, this, &CleanupController::writingChanged);
            connect(m_session, &LibraryEditSession::canUndoChanged, this, &CleanupController::canUndoChanged);
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                if (changeId == QStringLiteral("undo:last-save")) {
                    rescan(true);  // prior file bytes are back; the plan list is stale
                    refreshUnusedFiles(m_unusedLibraryPath);  // and so may be files that were removed
                    return;
                }
                if (changeId == RemoveUnusedFilesChange::changeId()) {
                    // The files are gone: the look is made again, and says what is left.
                    clearStagedStatusIfNothingStaged();
                    refreshUnusedFiles(m_unusedLibraryPath);
                    return;
                }
                for (auto it = m_stagedBySurvivor.begin(); it != m_stagedBySurvivor.end(); ++it) {
                    if (it->second.changeId == changeId) {
                        // That group is merged and gone. DuplicateTrackFinder
                        // groups by filename/title+artist+duration only, never
                        // cues or row existence, so removing it can't change
                        // any other group's own classification.
                        int index = indexOfSurvivor(it->first);
                        m_stagedBySurvivor.erase(it);
                        if (index >= 0) {
                            m_model.removePlansAt({index});
                        }
                        clearStagedStatusIfNothingStaged();
                        emit plansChanged();
                        emit includedChanged();
                        // The doomed copies were appended to the pending-
                        // deletion manifest as a real side effect.
                        refreshPendingDeletions();
                        break;
                    }
                }
            });
            connect(m_session, &LibraryEditSession::pendingChanged, this, &CleanupController::unusedFilesChanged);
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                m_stagedBySurvivor.clear();
                m_model.clearStaged();
                clearStagedStatusIfNothingStaged();
                emit plansChanged();
                emit includedChanged();
            });
        }
    }
    if (m_session) {
        if (m_format == "engine") {
            m_session->setLibraryPaths(QString(), m_path);
        } else {
            m_session->setLibraryPaths(m_path, QString());
        }
    }
}

// How many database writes this save may make (drives the scratch-copy
// decision): every listed plan's row removals, cue merges and field
// propagations, the most that could be staged. Same tally the old
// all-in-one task used, over every plan rather than the included ones.
int CleanupController::cleanupItemCountHint() const
{
    int count = 0;
    for (const auto &plan : m_model.plans()) {
        // Catalogued removals only. This hint is what
        // shouldUseWholeFileReplace() weighs a whole-database copy
        // against, so it has to mean "database writes coming" -- and a
        // stray file's removal is a line in a manifest, not a row. On a
        // real stick counting them added 632 phantom writes, which would
        // push a two-group cleanup onto the scratch-copy path.
        count += static_cast<int>(plan.toRemove.size()) - static_cast<int>(plan.unreferencedFilesToDelete.size())
            - static_cast<int>(plan.unreferencedFilesHeldBack.size());
        // One per catalog that will be written, for the same reason the
        // comment above gives: this number has to mean "database writes
        // coming", and a cue write per catalog is one each.
        for (const auto &row : plan.survivor.catalogRows) {
            if (domain::catalogNeedsMergedCues(plan, row.format)) {
                count++;
            }
        }
        if (plan.survivor.catalogRows.empty() && plan.mergedCuesForSurvivor.size() > plan.survivor.cues.size()) {
            count++;
        }
        if (plan.bpmForSurvivor || plan.keyForSurvivor || plan.artworkPathForSurvivor) {
            count++;
        }
    }
    return count;
}

void CleanupController::stagePlan(size_t rawIndex)
{
    const auto &plans = m_model.plans();
    if (rawIndex >= plans.size()) {
        return;
    }
    if (!m_session) {
        attachSession();
        if (!m_session) {
            setErrorMessage("This stick's library could not be identified; nothing was changed.");
            return;
        }
    }
    if (writing()) {
        setErrorMessage(writingRefusalText());
        return;
    }
    if (unusedFilesStaged()) {
        setErrorMessage("The removal of unused files is staged and saves on its own: save it or take it back first.");
        return;
    }
    const auto &plan = plans[rawIndex];
    auto change = std::make_unique<CleanupGroupChange>(m_format, m_path, plan, cleanupItemCountHint());
    QString changeId = change->id();
    QString description = change->description();
    if (!m_session->stage(std::move(change))) {
        return;  // the session reported the lock refusal; the page shows it
    }
    m_stagedBySurvivor[plan.survivor.sourceId] = {changeId, description};
    m_model.setStaged(rawIndex, true, description);
    emit plansChanged();
}

// Stages every currently-included group; the page's Save writes them.
// Does NOT delete any audio file, see the class comment.
void CleanupController::apply(bool matchingSearchOnly)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (writing()) {
        setErrorMessage(writingRefusalText());
        return;
    }
    int staged = 0;
    const size_t count = m_model.plans().size();
    for (size_t i = 0; i < count; ++i) {
        if (!m_model.included(i) || m_stagedBySurvivor.count(m_model.plans()[i].survivor.sourceId)) {
            continue;
        }
        if (matchingSearchOnly && !m_model.isVisible(i)) {
            continue;
        }
        stagePlan(i);
        staged++;
        if (m_session && !m_session->lockHeld()) {
            return;  // refused at the first one; no point trying the rest
        }
    }
    if (staged > 0) {
        setStagedStatusMessage(staged == 1 ? QStringLiteral("Staged 1 group. Press Save to clean it up on the stick.")
                                           : QStringLiteral("Staged %1 groups. Press Save to clean them up on the stick.")
                                                 .arg(staged));
    }
}

void CleanupController::unstageAll()
{
    if (m_stagedBySurvivor.empty()) {
        return;
    }
    // Walks the staged map rather than the model rows: a row may be
    // filtered out of view by the search box while still staged, and
    // leaving those behind would be the opposite of what Escape means.
    for (const auto &[survivorId, staged] : m_stagedBySurvivor) {
        if (m_session) {
            m_session->unstage(staged.changeId);
        }
    }
    m_stagedBySurvivor.clear();
    for (std::size_t i = 0; i < m_model.plans().size(); ++i) {
        m_model.setStaged(i, false, QString());
    }
    clearStagedStatusIfNothingStaged();
    emit plansChanged();
}

void CleanupController::unstage(int row)
{
    int rawIndex = m_model.rawIndexForRow(row);
    if (rawIndex < 0) {
        return;
    }
    auto it = m_stagedBySurvivor.find(m_model.plans()[static_cast<size_t>(rawIndex)].survivor.sourceId);
    if (it == m_stagedBySurvivor.end()) {
        return;
    }
    if (m_session) {
        m_session->unstage(it->second.changeId);
    }
    m_stagedBySurvivor.erase(it);
    m_model.setStaged(static_cast<size_t>(rawIndex), false, QString());
    clearStagedStatusIfNothingStaged();
    emit plansChanged();
}

void CleanupController::undoLastOperation()
{
    if (busy() || !m_session) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    m_session->undoLastSave();
}

void CleanupController::refreshPendingDeletions()
{
    if (m_path.isEmpty()) {
        return;
    }
    fs::path stickRoot = pathFromQString(m_path).parent_path();
    infrastructure::cleanup::PendingDeletionManifest manifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot)), pathToUtf8(stickRoot));

    // Every entry on the stick, whichever catalog's cleanup orphaned the
    // file (PendingDeletion::format says which, and the page shows it).
    // The list used to be cut to the format a toggle on the page chose,
    // a leftover of the panel's time inside Clean Up: the deletion reads
    // every catalog before it removes anything, so the format changes
    // nothing about what is safe to delete, and the cut only hid half
    // the files. A file orphaned under both catalogs is listed once.
    std::vector<infrastructure::cleanup::PendingDeletion> filtered;
    std::set<std::string> listed;
    // readAll(), not list(): a manifest that is there and cannot be read is no empty one, and the page
    // would say that nothing waits while the files stay on the stick.
    std::vector<infrastructure::cleanup::PendingDeletion> entries;
    if (!manifest.readAll(entries)) {
        entries.clear();
        setErrorMessage(QStringLiteral("The list of files waiting to be deleted could not be read, so it is not shown. "
                                       "Nothing was changed. Check the stick, then open this page again."));
    }
    for (auto &entry : entries) {
        if (!listed.insert(entry.filePath).second) {
            continue;
        }
        // fileSizeBytes is never persisted in the manifest (see its own
        // doc comment). Stat it fresh here so "how much space would
        // deleting this free up" reflects the file's real current size,
        // not a guess. 0 if the file's already gone; still worth listing
        // (deleteSelectedPendingFiles() clears an already-absent entry
        // from the manifest instead of erroring).
        entry.fileSizeBytes = application::fileSizeOnDisk(entry.filePath).value_or(0);
        filtered.push_back(std::move(entry));
    }
    m_pendingModel.setEntries(std::move(filtered));
    emit pendingDeletionsChanged();
    refreshStaleBackups();
}

std::set<std::string> CleanupController::sessionBackupIds() const
{
    std::set<std::string> ids;
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(m_path);
    if (libraryId.isEmpty()) {
        return ids;
    }
    // The live session's, and the last save's once the page that made it
    // is gone (#79): Free Up Space used to know only live sessions, and
    // deleted the newest save's records as soon as its page was left.
    for (const QString &id : registry->lastSaveBackupIds(libraryId)) {
        ids.insert(id.toStdString());
    }
    return ids;
}

void CleanupController::refreshStaleBackups()
{
    if (m_path.isEmpty()) {
        return;
    }
    const int generation = ++m_staleGeneration;
    if (!m_listingStaleBackups) {
        m_listingStaleBackups = true;
        emit staleBackupsChanged();
    }
    auto *watcher = new QFutureWatcher<StaleBackupsListResult>(this);
    connect(watcher, &QFutureWatcher<StaleBackupsListResult>::finished, this, [this, watcher]() {
        watcher->deleteLater();
        StaleBackupsListResult result = takeResult(*watcher);
        if (result.generation != m_staleGeneration) {
            return;  // a newer listing is on its way
        }
        m_staleBackups = std::move(result.backups);
        m_listingStaleBackups = false;
        emit staleBackupsChanged();
    });
    watcher->setFuture(QtConcurrent::run(
        [backupDir = backupDirForCatalog(m_path), keep = sessionBackupIds(), generation]() mutable {
            return runListStaleBackupsTask(std::move(backupDir), std::move(keep), generation);
        }));
}

void CleanupController::refreshUnusedFiles(const QString &libraryPath)
{
    if (libraryPath.isEmpty()) {
        return;
    }
    const int generation = ++m_unusedGeneration;
    m_unusedLibraryPath = libraryPath;
    m_unusedScanning = true;
    emit unusedFilesChanged();
    auto *watcher = new QFutureWatcher<UnusedFilesTaskResult>(this);
    connect(watcher, &QFutureWatcher<UnusedFilesTaskResult>::finished, this, [this, watcher]() {
        watcher->deleteLater();
        UnusedFilesTaskResult result = takeResult(*watcher);
        if (result.generation != m_unusedGeneration) {
            return;  // a newer look is on its way
        }
        m_unusedFiles = std::move(result.scan);
        m_unusedError = result.errorMessage;
        m_unusedScanning = false;
        m_unusedLooked = true;
        emit unusedFilesChanged();
    });
    watcher->setFuture(QtConcurrent::run([libraryPath, generation]() {
        UnusedFilesTaskResult result;
        result.generation = generation;
        try {
            const application::CancellationToken cancel = application::CancellationToken::none();
            // Every library on the stick, not the one the page works in:
            // one that is there and cannot be read refuses the look.
            const auto catalogs = readAllStickCatalogTracks(libraryPath.toStdString(), cancel);
            result.scan = infrastructure::cleanup::scanUnusedFiles(
                infrastructure::paths::stickRootForCatalogPath(libraryPath.toStdString()), catalogs.failed, cancel);
        } catch (const std::exception &e) {
            result.errorMessage = QString::fromUtf8(e.what());
        }
        return result;
    }));
}

QVariantList CleanupController::unusedFilesList() const
{
    QVariantList list;
    if (m_unusedScanning || !m_unusedFiles.usable) {
        return list;
    }
    for (const auto &file : m_unusedFiles.files) {
        QVariantMap entry;
        entry["path"] = QString::fromStdString(file.relativePath);
        entry["bytesHuman"] = humanSize(file.bytes);
        switch (file.kind) {
        case infrastructure::cleanup::UnusedFileKind::Analysis:
            entry["kind"] = QStringLiteral("analysis");
            break;
        case infrastructure::cleanup::UnusedFileKind::Artwork:
            entry["kind"] = QStringLiteral("artwork");
            break;
        case infrastructure::cleanup::UnusedFileKind::WriteTemp:
            entry["kind"] = QStringLiteral("leftover");
            break;
        }
        list.push_back(entry);
    }
    return list;
}

bool CleanupController::unusedFilesStaged() const
{
    return m_session && m_session->hasChange(RemoveUnusedFilesChange::changeId());
}

bool CleanupController::stageUnusedFilesRemoval()
{
    if (busy() || m_unusedScanning || !m_unusedLooked || !m_unusedFiles.usable || m_unusedFiles.files.empty()) {
        return false;
    }
    setErrorMessage({});
    if (!m_session) {
        attachSession();
        if (!m_session) {
            setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
            return false;
        }
    }
    if (writing()) {
        setErrorMessage(QStringLiteral("A write is running. Stage the removal once it has finished."));
        return false;
    }
    if (m_session->hasChange(RemoveUnusedFilesChange::changeId())) {
        return true;
    }
    // A save of its own: Undo Last Save restores what the last save held, so it can never reach past this
    // removal to rows that name what it took. Anything else waiting would be saved with it.
    if (m_session->pendingCount() > 0 || !m_stagedBySurvivor.empty()) {
        setErrorMessage(QStringLiteral("Save or take back the other changes first: the removal of unused files is "
                                       "a save of its own, so Undo can put exactly these files back."));
        return false;
    }
    // Every file is backed up on the stick before it goes, so Undo can put each back: the stick needs room
    // for all of them at once.
    constexpr std::uint64_t InHand = 16ull * 1024 * 1024;  // the backup's record
    const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(m_unusedLibraryPath.toStdString());
    if (const auto available = stickBytesAvailable(stickRoot); available && *available < m_unusedFiles.bytes + InHand) {
        setErrorMessage(QStringLiteral("Seabass did not stage this. Before it removes a file, it keeps a backup of "
                                       "it on the stick so Undo can put it back, and the stick has %1 free where "
                                       "these backups need %2. Make room on the stick, for example by pruning the "
                                       "backups of earlier saves under Free Up Space, then try again.")
                            .arg(humanSize(*available), humanSize(m_unusedFiles.bytes + InHand)));
        return false;
    }
    std::vector<std::string> relative;
    relative.reserve(m_unusedFiles.files.size());
    for (const auto &file : m_unusedFiles.files) {
        relative.push_back(file.relativePath);
    }
    const std::string libraryPath = m_unusedLibraryPath.toStdString();
    auto change = std::make_unique<RemoveUnusedFilesChange>(
        QString::fromStdString(stickRoot), std::move(relative), [libraryPath]() {
            return readAllStickCatalogTracks(libraryPath, application::CancellationToken::none()).failed;
        });
    if (!m_session->stage(std::move(change))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    setStagedStatusMessage(QStringLiteral("Staged removing %1 files no library uses (%2). Press Save to remove them; "
                                          "whatever else is staged by then is saved with them, and Undo puts it all "
                                          "back.")
                               .arg(m_unusedFiles.files.size())
                               .arg(humanSize(m_unusedFiles.bytes)));
    emit unusedFilesChanged();
    return true;
}

void CleanupController::unstageUnusedFilesRemoval()
{
    if (m_session && m_session->hasChange(RemoveUnusedFilesChange::changeId())) {
        m_session->unstage(RemoveUnusedFilesChange::changeId());
        clearStagedStatusIfNothingStaged();
        emit unusedFilesChanged();
    }
}

QVariantMap CleanupController::unusedFiles() const
{
    QVariantMap m;
    int analysis = 0;
    int artwork = 0;
    int temp = 0;
    for (const auto &file : m_unusedFiles.files) {
        switch (file.kind) {
        case infrastructure::cleanup::UnusedFileKind::Analysis:
            ++analysis;
            break;
        case infrastructure::cleanup::UnusedFileKind::Artwork:
            ++artwork;
            break;
        case infrastructure::cleanup::UnusedFileKind::WriteTemp:
            ++temp;
            break;
        }
    }
    QString state = QStringLiteral("idle");
    QString refusal;
    if (m_unusedScanning) {
        state = QStringLiteral("scanning");
    } else if (m_unusedLooked) {
        if (!m_unusedError.isEmpty()) {
            state = QStringLiteral("refused");
            refusal = QStringLiteral("Looking for unused files failed (%1), so nothing is offered.").arg(m_unusedError);
        } else if (!m_unusedFiles.usable) {
            state = QStringLiteral("refused");
            refusal = QString::fromStdString(m_unusedFiles.refusal);
        } else {
            state = m_unusedFiles.files.empty() ? QStringLiteral("nothing") : QStringLiteral("list");
        }
    }
    QStringList notes;
    for (const std::string &note : m_unusedFiles.notes) {
        notes << QString::fromStdString(note);
    }
    QStringList consulted;
    for (const std::string &name : m_unusedFiles.consulted) {
        consulted << QString::fromStdString(name);
    }
    m["state"] = state;
    m["fileCount"] = static_cast<int>(m_unusedFiles.files.size());
    m["bytesHuman"] = humanSize(m_unusedFiles.bytes);
    m["analysisCount"] = analysis;
    m["artworkCount"] = artwork;
    m["tempCount"] = temp;
    m["notes"] = notes;
    m["consulted"] = consulted;
    m["walkIncomplete"] = m_unusedFiles.walkIncomplete;
    m["refusal"] = refusal;
    return m;
}

QVariantList CleanupController::staleBackups() const
{
    QVariantList list;
    for (const auto &backup : m_staleBackups) {
        list << QVariantMap{
            {"id", backup.id},
            {"label", backup.label},
            {"when", backup.when},
            {"sizeHuman", humanSize(backup.bytes)},
            {"bytes", static_cast<qulonglong>(backup.bytes)},
        };
    }
    return list;
}

QString CleanupController::staleBackupBytesHuman() const
{
    std::uint64_t total = 0;
    for (const auto &backup : m_staleBackups) {
        total += backup.bytes;
    }
    return humanSize(total);
}

void CleanupController::pruneStaleBackups()
{
    if (busy() || m_staleBackups.empty()) {
        return;
    }
    // Locked on the key the library's edit session uses; checked against
    // the stick that was read, not whichever one is at m_path now.
    const QString libraryId = m_session ? m_session->libraryId()
                                        : EditSessionRegistry::instance()->libraryIdForPath(m_path);
    if (auto refusal = m_writeHold.acquire({libraryId}, QString(), {}, {m_path}, {m_pathStrongId})) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder);
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        return;
    }

    std::set<std::string> shown;
    for (const auto &backup : m_staleBackups) {
        shown.insert(backup.id.toStdString());
    }
    setErrorMessage({});
    setStatusMessage({});
    setScanProgress(0, 0);
    m_pendingDeleteCancel = application::CancellationToken();
    m_pruning = true;
    setDeleting(true);
    setWriting(true);

    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Deleting backups from a USB stick"));
    // The keep set is worked out now, right before the write, not taken
    // from the listing: a save since then has records Undo needs.
    m_pruneWatcher.setFuture(QtConcurrent::run(
        [keepAwake, path = m_path, keep = sessionBackupIds(), shown = std::move(shown),
         cancel = m_pendingDeleteCancel]() mutable {
            return runPruneStaleBackupsTask(path, std::move(keep), std::move(shown), cancel);
        }));
}

void CleanupController::onPruneFinished()
{
    QString thrown;
    StaleBackupsPruneResult result = takeResult(m_pruneWatcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_writeHold.release(thrown.isEmpty() && result.errorMessage.isEmpty() && result.failed == 0 && !result.cancelled);
    m_pruning = false;
    setDeleting(false);
    setWriting(false);

    QVariantMap summary{
        {"written", result.removed},
        {"total", result.total},
        {"unit", QStringLiteral("backups")},
        {"verb", QStringLiteral("deleted")},
        {"cancelled", result.cancelled},
        {"error", result.errorMessage},
    };
    if (result.failed > 0 && result.errorMessage.isEmpty()) {
        summary.insert(QStringLiteral("warning"),
                       QStringLiteral("%1 backup(s) could not be deleted and are still on the stick.")
                           .arg(result.failed));
    }
    emit staleBackupsPruneFinished(summary);
    refreshStaleBackups();
    if (m_rescanAfterWrite) {
        m_rescanAfterWrite = false;
        rescan(true);
    }
}

QString CleanupController::totalPendingBytesHuman() const
{
    return humanSize(m_pendingModel.totalBytes());
}

QString CleanupController::includedPendingBytesHuman() const
{
    return humanSize(m_pendingModel.includedBytes());
}

void CleanupController::setPendingDeletionIncluded(int index, bool included)
{
    m_pendingModel.setData(m_pendingModel.index(index), included, PendingDeletionListModel::IncludedRole);
    emit pendingDeletionsChanged();
}

void CleanupController::setAllPendingDeletionIncluded(bool included)
{
    m_pendingModel.setAllIncluded(included);
    emit pendingDeletionsChanged();
}

void CleanupController::deleteSelectedPendingFiles()
{
    if (busy()) {
        return;
    }
    auto selected = m_pendingModel.includedEntries();
    if (selected.empty()) {
        return;
    }

    // A direct write on the library: same lock the staged edits take,
    // held for exactly this run.
    // Locked on the key the library's edit session uses; checked against
    // the stick that was read, not whichever one is at m_path now.
    const QString libraryId = m_session ? m_session->libraryId()
                                        : EditSessionRegistry::instance()->libraryIdForPath(m_path);
    if (auto refusal = m_writeHold.acquire({libraryId}, QString(), {}, {m_path}, {m_pathStrongId})) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder);
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        return;
    }

    setErrorMessage({});
    setStatusMessage({});
    setScanProgress(0, 0);
    m_pendingDeleteCancel = application::CancellationToken();
    setDeleting(true);
    setWriting(true);

    // Awake while files are deleted from the stick: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Deleting files from a USB stick"));
    m_pendingWriteWatcher.setFuture(QtConcurrent::run(
        [keepAwake, format = m_format, path = m_path, selected = std::move(selected), reporter = makeReporter([] { return true; }),
         cancel = m_pendingDeleteCancel]() mutable {
            return runDeletePendingTask(format, path, std::move(selected), reporter, cancel);
        }));
}

void CleanupController::cancelWrite()
{
    if (!writeCancellable()) {
        return;
    }
    m_pendingDeleteCancel.cancel();
    emit writingChanged();  // writeCancellable flipped
}

void CleanupController::onDeletePendingFinished()
{
    QString thrown;
    PendingDeletionApplyResult result = takeResult(m_pendingWriteWatcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_writeHold.release(thrown.isEmpty() && result.errorMessage.isEmpty() && result.failed == 0 && !result.cancelled);

    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
    } else {
        setStatusMessage(result.statusMessage);
    }
    setDeleting(false);
    setWriting(false);
    refreshPendingDeletions();
    if (m_rescanAfterWrite) {
        // Asked for while the files went; what a scan would have read
        // then is gone now, so this one starts afresh.
        m_rescanAfterWrite = false;
        rescan(true);
    }
    emit pendingDeletionsWriteFinished(QVariantMap{
        {"written", result.deleted},
        {"total", result.total},
        {"unit", QStringLiteral("files")},
        {"verb", QStringLiteral("deleted")},
        {"cancelled", result.cancelled},
        {"error", result.errorMessage},
    });
}

void CleanupController::setDeleting(bool deleting)
{
    if (m_deleting == deleting) {
        return;
    }
    m_deleting = deleting;
    emit busyChanged();
}

void CleanupController::setWriting(bool writing)
{
    if (m_writing == writing) {
        return;
    }
    m_writing = writing;
    emit writingChanged();
}

void CleanupController::setScanProgress(int current, int total)
{
    if (m_scanCurrent == current && m_scanTotal == total) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

void CleanupController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void CleanupController::setStagedStatusMessage(const QString &message)
{
    setStatusMessage(message);
    m_statusIsAboutStaging = !message.isEmpty();
}

void CleanupController::clearStagedStatusIfNothingStaged()
{
    if (m_statusIsAboutStaging && m_stagedBySurvivor.empty()) {
        setStatusMessage({});
    }
}

void CleanupController::setStatusMessage(const QString &message)
{
    m_statusIsAboutStaging = false;
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
