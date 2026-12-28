// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/sync_plan_list_model.hpp"

#include "domain/engine_cue_translation.hpp"

#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>

#include "gui/local_file_url.hpp"

namespace seabass::gui
{

using domain::SyncPlan;

namespace
{

// No waveform field -- see setAnalysis()'s comment.
QVariantMap trackToMap(const domain::Track &track)
{
    QVariantMap m;
    m["side"] = QString::fromStdString(track.format);
    m["sourceId"] = QString::fromStdString(track.sourceId);
    m["title"] = QString::fromStdString(track.title);
    m["artist"] = QString::fromStdString(track.artist);
    m["filename"] = QString::fromStdString(track.filename);
    m["filePath"] = QString::fromStdString(track.filePath);
    // A URL, as every other page's track maps carry it: the row's cover
    // and the player bar both hand it straight to an Image.
    m["artworkPath"] = toLocalFileUrl(track.artworkPath);
    m["durationMs"] = track.durationSeconds * 1000.0;
    m["bpm"] = track.bpm;
    m["key"] = QString::fromStdString(track.key);

    QVariantList cues;
    for (const auto &c : track.cues) {
        QVariantMap cueMap;
        cueMap["kind"] = c.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("hot") : QStringLiteral("memory");
        cueMap["hotCueNumber"] = c.hotCueNumber;
        cueMap["positionMs"] = c.positionMs;
        cueMap["isLoop"] = c.isLoop;
        cueMap["loopEndMs"] = c.loopEndMs;
        cueMap["color"] = QString::fromStdString(c.color);
        cueMap["comment"] = QString::fromStdString(c.comment);
        cues << cueMap;
    }
    m["cues"] = cues;
    return m;
}

const domain::Track &sourceOf(const SyncPlan &plan)
{
    return plan.direction == SyncPlan::Direction::ToB ? plan.match.trackA : plan.match.trackB;
}

const domain::Track &targetOf(const SyncPlan &plan)
{
    return plan.direction == SyncPlan::Direction::ToB ? plan.match.trackB : plan.match.trackA;
}

// What picking each side of a decision would write. A same-pair decision
// writes a side's own cues; a decision between two catalogs proposing cues
// for a third writes what each proposal carries.
domain::Track optionA(const domain::CrossSourceSyncConflict &conflict)
{
    domain::Track track = conflict.sourceA;
    if (!conflict.samePair) {
        track.cues = conflict.cuesFromA;
    }
    return track;
}

domain::Track optionB(const domain::CrossSourceSyncConflict &conflict)
{
    domain::Track track = conflict.sourceB;
    if (!conflict.samePair) {
        track.cues = conflict.cuesFromB;
    }
    return track;
}

// A track as ChangedSinceChosen keeps it: as planKeyAt() names a target.
QString markKeyOf(const domain::Track &track)
{
    return track.sourceId.empty() ? QString() : QString::fromStdString(track.format + ":" + track.sourceId);
}

int hotCount(const std::vector<domain::CuePoint> &cues)
{
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [](const domain::CuePoint &cue) {
        return cue.kind == domain::CuePoint::Kind::Hot;
    }));
}

bool trackMatches(const domain::Track &track, const QString &query)
{
    return QString::fromStdString(track.title).contains(query, Qt::CaseInsensitive)
        || QString::fromStdString(track.artist).contains(query, Qt::CaseInsensitive);
}

}  // namespace

SyncPlanListModel::SyncPlanListModel(QObject *parent) : QAbstractListModel(parent) {}

int SyncPlanListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_rows.size());
}

QVariant SyncPlanListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<std::size_t>(index.row()) >= m_rows.size()) {
        return {};
    }
    const Row &row = m_rows[static_cast<std::size_t>(index.row())];

    if (row.decision) {
        const auto &conflict = m_conflicts[row.index];
        switch (role) {
        case SectionRole:
            return QStringLiteral("decision");
        case NeedsDecisionRole:
            return true;
        case PlanIndexRole:
            return -1;
        case ConflictIndexRole:
            return static_cast<int>(row.index);
        case SamePairRole:
            return conflict.samePair;
        case SourceFormatRole:
            return QString();
        case TargetFormatRole:
            return conflict.samePair ? QString() : QString::fromStdString(conflict.target.format);
        case FilenameRole:
            return QString::fromStdString(conflict.target.filename.empty() ? conflict.sourceA.filename
                                                                           : conflict.target.filename);
        case TracksRole:
            return QVariantList{trackToMap(optionA(conflict)), trackToMap(optionB(conflict))};
        case CueSummaryRole:
            return choiceSummary(conflict);
        case CueChangeRole:
            return QVariantMap();
        case JunkCuesRole:
            return QVariantList{conflict.sourceAHasJunkCue, conflict.sourceBHasJunkCue};
        case ReasonRole:
            return reasonOf(conflict);
        case IncludedRole:
        case StagedRole:
            return false;
        case StagedDescriptionRole:
        case AnalysisRole:
            return QString();
        case AnalysisOnlyRole:
            return false;
        case ChangedSinceChosenRole:
            return conflictChangedSinceChosen(static_cast<int>(row.index));
        case OptionLabelsRole:
            return QVariantList{QString::fromStdString(conflict.labelA), QString::fromStdString(conflict.labelB)};
        case KeepBothLabelRole:
            return QString::fromStdString(conflict.keepBothLabel);
        case OffersRole:
            return QVariantList{conflict.offersA, conflict.offersB};
        default:
            return {};
        }
    }

    const auto &plan = m_plans[row.index];
    const PlanAnalysis &analysis = m_analysis[row.index];
    switch (role) {
    case SectionRole:
        return QStringLiteral("ready");
    case NeedsDecisionRole:
    case SamePairRole:
        return false;
    case PlanIndexRole:
        return static_cast<int>(row.index);
    case ConflictIndexRole:
        return -1;
    case SourceFormatRole:
        return QString::fromStdString(sourceOf(plan).format);
    case TargetFormatRole:
        return QString::fromStdString(targetOf(plan).format);
    case FilenameRole:
        return QString::fromStdString(sourceOf(plan).filename);
    case TracksRole:
        return QVariantList{trackToMap(sourceOf(plan)), trackToMap(targetOf(plan))};
    case CueSummaryRole:
        // Its cues are in step: no change to count, none invented.
        return analysis.only ? analysisOnlyCueSummary() : cueSummary(plan);
    case CueChangeRole: {
        const domain::CueChange change = analysis.only ? domain::CueChange{} : cueChangeOf(plan);
        return QVariantMap{
            {QStringLiteral("gainedHot"), change.gainedHot},
            {QStringLiteral("keptHot"), change.keptHot},
            {QStringLiteral("droppedHot"), change.droppedHot},
            {QStringLiteral("gainedMemory"), change.gainedMemory},
            {QStringLiteral("keptMemory"), change.keptMemory},
            {QStringLiteral("droppedMemory"), change.droppedMemory},
        };
    }
    case JunkCuesRole:
        return QVariantList{false, false};
    case ReasonRole:
        // What happens to Engine's loops on rekordbox's pads (#516).
        return QString::fromStdString(plan.padNote);
    case OptionLabelsRole:
        return QVariantList{QString(), QString()};
    case KeepBothLabelRole:
        return QString();
    case OffersRole:
        return QVariantList{false, false};
    case IncludedRole:
        return static_cast<bool>(m_included[row.index]);
    case StagedRole:
        return !m_stagedDescriptions[row.index].isEmpty();
    case StagedDescriptionRole:
        return m_stagedDescriptions[row.index];
    case AnalysisOnlyRole:
        return analysis.only;
    case AnalysisRole:
        return analysisText(analysis.parts);
    case ChangedSinceChosenRole:
        return changedSinceChosen(static_cast<int>(row.index));
    default:
        return {};
    }
}

QHash<int, QByteArray> SyncPlanListModel::roleNames() const
{
    return {
        {SectionRole, "section"},
        {NeedsDecisionRole, "needsDecision"},
        {PlanIndexRole, "planIndex"},
        {ConflictIndexRole, "conflictIndex"},
        {SamePairRole, "samePair"},
        {SourceFormatRole, "sourceFormat"},
        {TargetFormatRole, "targetFormat"},
        {FilenameRole, "filename"},
        {TracksRole, "tracks"},
        {CueSummaryRole, "cueSummary"},
        {CueChangeRole, "cueChange"},
        {JunkCuesRole, "junkCues"},
        {ReasonRole, "reason"},
        {IncludedRole, "included"},
        {StagedRole, "staged"},
        {StagedDescriptionRole, "stagedDescription"},
        {AnalysisOnlyRole, "analysisOnly"},
        {AnalysisRole, "analysis"},
        {ChangedSinceChosenRole, "changedSinceChosen"},
        {OptionLabelsRole, "optionLabels"},
        {KeepBothLabelRole, "keepBothLabel"},
        {OffersRole, "offers"},
    };
}

void SyncPlanListModel::setAnalysis(std::vector<domain::SyncPlan> plans,
                                    std::vector<domain::CrossSourceSyncConflict> conflicts,
                                    const std::vector<SyncAnalysisOnlyTrack> &analysisOnly,
                                    const std::map<std::string, SyncRiderAnalysis> &riders)
{
    beginResetModel();
    m_plans = std::move(plans);
    m_analysis.assign(m_plans.size(), PlanAnalysis{});
    for (std::size_t i = 0; i < m_plans.size(); ++i) {
        const domain::Track &target = targetOf(m_plans[i]);
        if (target.format != "engine") {
            continue;
        }
        if (const auto rider = riders.find(target.sourceId); rider != riders.end()) {
            m_analysis[i].parts = rider->second.parts;
            m_analysis[i].digest = rider->second.digest;
        }
    }
    // rekordbox to Engine, nothing in cuesToApply: never a SyncPlanChange
    // (SyncController stages a SyncAnalysisChange for it), but a plan to
    // every tick, search and count.
    for (const SyncAnalysisOnlyTrack &track : analysisOnly) {
        SyncPlan plan;
        plan.kind = SyncPlan::Kind::AlreadyConsistent;
        plan.direction = SyncPlan::Direction::ToB;
        plan.match.trackA = track.rekordbox;
        plan.match.trackB = track.engine;
        m_plans.push_back(std::move(plan));
        m_analysis.push_back({true, track.analysis, track.analysisDigest});
    }
    m_stagedDescriptions.assign(m_plans.size(), QString());
    m_included.assign(m_plans.size(), true);
    // Read again, a row the save left alone holds what the stick has now,
    // which nobody has chosen yet (#425).
    for (std::size_t i = 0; i < m_plans.size(); ++i) {
        if (changedSinceChosen(static_cast<int>(i))) {
            m_included[i] = false;
        }
    }
    m_conflicts = std::move(conflicts);
    rebuildRows();
    endResetModel();
    emit countsChanged();
}

void SyncPlanListModel::addPlan(domain::SyncPlan plan)
{
    const std::size_t planIndex = m_plans.size();
    const bool visible = planMatches(plan);
    // A cue sync: listed with the others, before the analysis-only tracks.
    const auto before = std::find_if(m_rows.begin(), m_rows.end(), [this](const Row &r) {
        return !r.decision && m_analysis[r.index].only;
    });
    const int row = static_cast<int>(before - m_rows.begin());
    if (visible) {
        beginInsertRows(QModelIndex(), row, row);
    }
    m_plans.push_back(std::move(plan));
    m_analysis.push_back(PlanAnalysis{});
    m_stagedDescriptions.push_back(QString());
    m_included.push_back(true);
    if (visible) {
        m_rows.insert(m_rows.begin() + row, Row{false, planIndex});
        endInsertRows();
    }
    emit countsChanged();
}

void SyncPlanListModel::removeConflictAt(int conflictIndex)
{
    if (conflictIndex < 0 || static_cast<std::size_t>(conflictIndex) >= m_conflicts.size()) {
        return;
    }
    const auto removed = static_cast<std::size_t>(conflictIndex);
    const int row = rowOfConflict(removed);
    if (row >= 0) {
        beginRemoveRows(QModelIndex(), row, row);
        m_rows.erase(m_rows.begin() + row);
    }
    m_conflicts.erase(m_conflicts.begin() + conflictIndex);
    for (Row &r : m_rows) {
        if (r.decision && r.index > removed) {
            r.index--;
        }
    }
    if (row >= 0) {
        endRemoveRows();
    }
    announceShiftedIndexes(true, removed);
    emit countsChanged();
}

void SyncPlanListModel::removePlanAt(int index)
{
    if (index < 0 || static_cast<std::size_t>(index) >= m_plans.size()) {
        return;
    }
    const auto removed = static_cast<std::size_t>(index);
    const int row = rowOfPlan(removed);
    if (row >= 0) {
        beginRemoveRows(QModelIndex(), row, row);
        m_rows.erase(m_rows.begin() + row);
    }
    m_plans.erase(m_plans.begin() + index);
    m_analysis.erase(m_analysis.begin() + index);
    m_stagedDescriptions.erase(m_stagedDescriptions.begin() + index);
    m_included.erase(m_included.begin() + index);
    // Every row past the removed plan points one further than it should
    // now, whether or not the removed one was itself on screen.
    for (Row &r : m_rows) {
        if (!r.decision && r.index > removed) {
            r.index--;
        }
    }
    if (row >= 0) {
        endRemoveRows();
    }
    announceShiftedIndexes(false, removed);
    emit countsChanged();
}

void SyncPlanListModel::setFilter(const QString &query)
{
    if (query == m_filter) {
        return;
    }
    beginResetModel();
    m_filter = query;
    rebuildRows();
    endResetModel();
    emit countsChanged();
}

bool SyncPlanListModel::isPlanVisible(int planIndex) const
{
    return planIndex >= 0 && rowOfPlan(static_cast<std::size_t>(planIndex)) >= 0;
}

void SyncPlanListModel::setIncluded(int planIndex, bool included)
{
    if (planIndex < 0 || static_cast<std::size_t>(planIndex) >= m_plans.size()) {
        return;
    }
    if (included) {
        forgetChangedSinceChosen(planIndex);
    }
    m_included[static_cast<std::size_t>(planIndex)] = included;
    const int row = rowOfPlan(static_cast<std::size_t>(planIndex));
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row), {IncludedRole});
    }
    emit countsChanged();
}

void SyncPlanListModel::setAllIncluded(bool included)
{
    for (const Row &row : m_rows) {
        if (!row.decision && !(included && changedSinceChosen(static_cast<int>(row.index)))) {
            m_included[row.index] = included;
        }
    }
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {IncludedRole});
    }
    emit countsChanged();
}

bool SyncPlanListModel::included(int planIndex) const
{
    return planIndex >= 0 && static_cast<std::size_t>(planIndex) < m_included.size()
        && m_included[static_cast<std::size_t>(planIndex)];
}

bool SyncPlanListModel::isAnalysisOnly(int planIndex) const
{
    return planIndex >= 0 && static_cast<std::size_t>(planIndex) < m_analysis.size()
        && m_analysis[static_cast<std::size_t>(planIndex)].only;
}

SyncRowAnalysis SyncPlanListModel::analysis(int planIndex) const
{
    if (planIndex < 0 || static_cast<std::size_t>(planIndex) >= m_analysis.size()) {
        return {};
    }
    return m_analysis[static_cast<std::size_t>(planIndex)].parts;
}

std::string SyncPlanListModel::analysisDigest(int planIndex) const
{
    if (planIndex < 0 || static_cast<std::size_t>(planIndex) >= m_analysis.size()) {
        return {};
    }
    return m_analysis[static_cast<std::size_t>(planIndex)].digest;
}

int SyncPlanListModel::analysisOnlyCount() const
{
    return static_cast<int>(
        std::count_if(m_analysis.begin(), m_analysis.end(), [](const PlanAnalysis &a) { return a.only; }));
}

QString SyncPlanListModel::analysisText(const SyncRowAnalysis &analysis)
{
    const QString leftOut = !analysis.gridLeftOut ? QString()
        : analysis.gridNotCompared
        ? QStringLiteral("Beat grid left out: it could not be compared with Engine's at its cue points. Engine keeps its "
                         "beat grid, and its cue points stay as they are on it")
        : QStringLiteral("Beat grid left out: Engine's cue points would be off its beats. Engine keeps its beat grid, and "
                         "its cue points stay as they are");
    if (!analysis.any()) {
        return leftOut;
    }
    QString text = analysis.grid && analysis.waveform ? QStringLiteral("Beat grid and waveform from rekordbox")
        : analysis.grid                               ? QStringLiteral("Beat grid from rekordbox")
                                                      : QStringLiteral("Waveform from rekordbox");
    if (analysis.completes) {
        text += QStringLiteral(", then loads without analysis on the player");
    }
    if (!leftOut.isEmpty()) {
        text += QStringLiteral(". ") + leftOut;
    }
    return text;
}

QString SyncPlanListModel::analysisOnlyCueSummary()
{
    return QStringLiteral("cues in step");
}

bool SyncPlanListModel::isStaged(int planIndex) const
{
    return planIndex >= 0 && static_cast<std::size_t>(planIndex) < m_stagedDescriptions.size()
        && !m_stagedDescriptions[static_cast<std::size_t>(planIndex)].isEmpty();
}

int SyncPlanListModel::visiblePlanCount() const
{
    return static_cast<int>(std::count_if(m_rows.begin(), m_rows.end(), [](const Row &r) { return !r.decision; }));
}

int SyncPlanListModel::visibleConflictCount() const
{
    return static_cast<int>(m_rows.size()) - visiblePlanCount();
}

int SyncPlanListModel::selectedCount() const
{
    int count = 0;
    for (int i = 0; i < planCount(); ++i) {
        if (included(i) && !isStaged(i)) {
            count++;
        }
    }
    return count;
}

int SyncPlanListModel::selectedVisibleCount() const
{
    int count = 0;
    for (const Row &row : m_rows) {
        const int i = static_cast<int>(row.index);
        if (!row.decision && included(i) && !isStaged(i)) {
            count++;
        }
    }
    return count;
}

QString SyncPlanListModel::planKeyAt(int index) const
{
    if (index < 0 || static_cast<std::size_t>(index) >= m_plans.size()) {
        return {};
    }
    const domain::Track &target = targetOf(m_plans[static_cast<std::size_t>(index)]);
    return QString::fromStdString(target.format) + ":" + QString::fromStdString(target.sourceId);
}

QStringList SyncPlanListModel::markKeysAt(int index) const
{
    if (index < 0 || static_cast<std::size_t>(index) >= m_plans.size()) {
        return {};
    }
    const domain::SyncMatch &match = m_plans[static_cast<std::size_t>(index)].match;
    return {markKeyOf(match.trackA), markKeyOf(match.trackB)};
}

bool SyncPlanListModel::changedSinceChosen(int index) const
{
    return !isStaged(index) && StagedPlanModel::changedSinceChosen(index);
}

bool SyncPlanListModel::conflictChangedSinceChosen(int conflictIndex) const
{
    if (m_changed.isEmpty() || conflictIndex < 0 || conflictIndex >= conflictCount()) {
        return false;
    }
    const domain::CrossSourceSyncConflict &conflict = m_conflicts[static_cast<std::size_t>(conflictIndex)];
    return m_changed.hasAny({markKeyOf(conflict.sourceA), markKeyOf(conflict.sourceB), markKeyOf(conflict.target)});
}

void SyncPlanListModel::applyChangedMarks()
{
    for (int i = 0; i < planCount(); ++i) {
        if (changedSinceChosen(i)) {
            m_included[static_cast<std::size_t>(i)] = false;
        }
    }
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {IncludedRole, ChangedSinceChosenRole});
    }
    emit countsChanged();
}

void SyncPlanListModel::setStaged(int index, bool staged, const QString &description)
{
    if (index < 0 || static_cast<std::size_t>(index) >= m_plans.size()) {
        return;
    }
    m_stagedDescriptions[static_cast<std::size_t>(index)] = staged ? description : QString();
    const int row = rowOfPlan(static_cast<std::size_t>(index));
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row), {StagedRole, StagedDescriptionRole, ChangedSinceChosenRole});
    }
    emit countsChanged();
}

void SyncPlanListModel::clearStaged()
{
    std::fill(m_stagedDescriptions.begin(), m_stagedDescriptions.end(), QString());
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {StagedRole, StagedDescriptionRole});
    }
    emit countsChanged();
    if (!m_changed.isEmpty()) {
        applyChangedMarks();  // no longer hidden by the staging
    }
}

// The way the row says it, for a DJ rather than for the writer: a hot cue
// the target already has is kept, not copied again, and one the write
// leaves out is replaced. See domain::describeCueChange().
// Counted in the source's terms when the target is Engine: a memory cue
// that lands on a pad and as the cue point is one memory cue to the DJ,
// not a hot cue and a memory cue (domain::cuesInTermsOf).
domain::CueChange SyncPlanListModel::cueChangeOf(const domain::SyncPlan &plan)
{
    const domain::Track &target = targetOf(plan);
    if (target.format != "engine") {
        return domain::describeCueChange(target.cues, plan.cuesToApply, plan.positionToleranceMs);
    }
    const std::vector<domain::CuePoint> &terms = sourceOf(plan).cues;
    const double tolerance = plan.positionToleranceMs;
    return domain::describeCueChange(domain::cuesInTermsOf(target.cues, terms, tolerance),
                                     domain::cuesInTermsOf(plan.cuesToApply, terms, tolerance), tolerance);
}

QVariantMap SyncPlanListModel::trackMap(const domain::Track &track)
{
    return trackToMap(track);
}

QString SyncPlanListModel::cueSummary(const domain::SyncPlan &plan)
{
    const domain::CueChange change = cueChangeOf(plan);
    QStringList parts;
    if (change.gainedHot > 0) {
        parts << QStringLiteral("+%1 hot").arg(change.gainedHot);
    }
    if (change.gainedMemory > 0) {
        parts << QStringLiteral("+%1 memory").arg(change.gainedMemory);
    }
    if (change.keptHot + change.keptMemory > 0) {
        parts << QStringLiteral("keeps %1").arg(change.keptHot + change.keptMemory);
    }
    if (change.droppedHot + change.droppedMemory > 0) {
        parts << QStringLiteral("replaces %1").arg(change.droppedHot + change.droppedMemory);
    }
    return parts.isEmpty() ? QStringLiteral("no change") : parts.join(QStringLiteral(", "));
}

QString SyncPlanListModel::reasonOf(const domain::CrossSourceSyncConflict &conflict)
{
    QString text = QString::fromStdString(conflict.reasonText);
    const std::string leftOut = domain::describeCuesLeftOut(conflict.cuesLeftOut, conflict.reasonText);
    if (!leftOut.empty()) {
        text += (text.isEmpty() ? QString() : QStringLiteral("\n")) + QString::fromStdString(leftOut);
    }
    return text;
}

QString SyncPlanListModel::choiceSummary(const domain::CrossSourceSyncConflict &conflict)
{
    return QStringLiteral("%1 hot vs %2 hot").arg(hotCount(optionA(conflict).cues)).arg(hotCount(optionB(conflict).cues));
}

bool SyncPlanListModel::planMatches(const domain::SyncPlan &plan) const
{
    return m_filter.isEmpty() || trackMatches(plan.match.trackA, m_filter) || trackMatches(plan.match.trackB, m_filter);
}

bool SyncPlanListModel::conflictMatches(const domain::CrossSourceSyncConflict &conflict) const
{
    return m_filter.isEmpty() || trackMatches(conflict.target, m_filter) || trackMatches(conflict.sourceA, m_filter)
        || trackMatches(conflict.sourceB, m_filter);
}

void SyncPlanListModel::rebuildRows()
{
    m_rows.clear();
    for (std::size_t i = 0; i < m_conflicts.size(); ++i) {
        if (conflictMatches(m_conflicts[i])) {
            m_rows.push_back({true, i});
        }
    }
    for (const bool analysisOnly : {false, true}) {
        for (std::size_t i = 0; i < m_plans.size(); ++i) {
            if (m_analysis[i].only == analysisOnly && planMatches(m_plans[i])) {
                m_rows.push_back({false, i});
            }
        }
    }
}

int SyncPlanListModel::rowOfPlan(std::size_t planIndex) const
{
    for (std::size_t row = 0; row < m_rows.size(); ++row) {
        if (!m_rows[row].decision && m_rows[row].index == planIndex) {
            return static_cast<int>(row);
        }
    }
    return -1;
}

// The rows past a removed plan or conflict were re-pointed above, and a
// delegate reads its index once, as a role: without this, a row on screen
// kept the index it was created with. Resolving one decision left every
// decision below it one past the end of the list, and its "Use These Cues"
// then did nothing at all (resolveConflict refuses an index out of range)
// -- found in the macOS round 8 manual checks, on the second of two
// tracks. The same for plans, whose rows go when their change is saved.
void SyncPlanListModel::announceShiftedIndexes(bool decisions, std::size_t removed)
{
    const int role = decisions ? ConflictIndexRole : PlanIndexRole;
    for (int row = 0; row < static_cast<int>(m_rows.size()); ++row) {
        const Row &r = m_rows[static_cast<std::size_t>(row)];
        if (r.decision == decisions && r.index >= removed) {
            emit dataChanged(index(row), index(row), {role});
        }
    }
}

int SyncPlanListModel::rowOfConflict(std::size_t conflictIndex) const
{
    for (std::size_t row = 0; row < m_rows.size(); ++row) {
        if (m_rows[row].decision && m_rows[row].index == conflictIndex) {
            return static_cast<int>(row);
        }
    }
    return -1;
}

}  // namespace seabass::gui
