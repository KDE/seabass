// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/product_names.hpp"

#include <algorithm>
#include <unordered_set>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/local_file_url.hpp"
#include "gui/sync_plan_list_model.hpp"
#include "domain/sync_planning.hpp"

namespace seabass::gui
{

namespace
{

// #236: "with rekordbox's beat grid, 3 cue points move, the largest by
// 12 ms; 1 stays where it is".
QString cueMoveSummary(const domain::CueGridMoveEdit &e)
{
    const long ms = std::lround(e.largestMoveMs);
    const QString moves = e.cuesMoving == 1
        ? QStringLiteral("with rekordbox's beat grid, 1 cue point moves, by %1 ms").arg(ms)
        : QStringLiteral("with rekordbox's beat grid, %1 cue points move, the largest by %2 ms").arg(e.cuesMoving).arg(ms);
    if (e.cuesStaying == 0) {
        return moves;
    }
    return moves
        + (e.cuesStaying == 1 ? QStringLiteral("; 1 stays where it is")
                              : QStringLiteral("; %1 stay where they are").arg(e.cuesStaying));
}

using domain::AnalysisEdit;
using domain::CueEdit;
using domain::EngineUpdateEdit;
using domain::MembershipEdit;
using domain::MetadataEdit;
using domain::PlaylistCreate;
using domain::PlaylistDelete;
using domain::PlaylistRename;
using domain::SyncPlan;
using domain::Track;
using domain::TrackToAdd;
using domain::TrackToRemove;
using Section = RekordboxExportSyncListModel::Section;

// In Section's order.
constexpr std::array<const char *, 11> SectionNames = {
    "conflicts",    "playlists",           "tracksToAdd",   "tracksToRemove", "membership",
    "metadataToEngine", "cuesToEngine", "restoresToRekordbox", "engineOwnKept",
    "engineOnlyPlaylists", "notAdded",
};

QString q(const std::string &text)
{
    return QString::fromStdString(text);
}

QString quotedText(const std::string &text)
{
    return QLatin1Char('"') + q(text) + QLatin1Char('"');
}

// Where a track's file is on the stick, as the CLI prints it.
QString pathOnStick(const Track &track, const std::string &stickRoot)
{
    const std::string relative = baselineStickRelativePath(stickRoot, track.filePath);
    if (!relative.empty()) {
        return q(relative);
    }
    return track.filePath.empty() ? QStringLiteral("(no file)") : q(track.filePath);
}

// " #3" for the third entry of the playlist, as the reader numbers it;
// empty when the track is not there or the reader could not say.
QString positionIn(const Track &track, const std::string &playlistPath)
{
    for (const auto &membership : track.playlists) {
        if (membership.name == playlistPath && membership.position >= 0) {  // path-ok: only shown
            return QStringLiteral(" #%1").arg(membership.position);
        }
    }
    return {};
}

QString stars(const std::optional<int> &rating)
{
    if (!rating || *rating == 0) {
        return QStringLiteral("unrated");
    }
    return *rating == 1 ? QStringLiteral("1 star") : QStringLiteral("%1 stars").arg(*rating);
}

QString directionOf(Section section)
{
    switch (section) {
    case Section::Playlists:
    case Section::TracksToAdd:
    case Section::TracksToRemove:
    case Section::Membership:
    case Section::MetadataToEngine:
    case Section::CuesToEngine:
        return QStringLiteral("to Engine");
    case Section::RestoresToRekordbox:
        return QStringLiteral("back to rekordbox");
    case Section::EngineOwnKept:
    case Section::EngineOnlyPlaylists:
        return QStringLiteral("kept");
    case Section::Conflicts:
    case Section::NotAdded:
        break;
    }
    return {};
}

const domain::EngineUpdateItemHeader &headerOf(const EngineUpdateEdit &edit)
{
    return std::visit([](const auto &e) -> const domain::EngineUpdateItemHeader & { return e.header; }, edit);
}

// The track a conflict is about, from whichever of its choices names one.
std::optional<Track> trackOfChoice(const std::vector<EngineUpdateEdit> &choice)
{
    for (const auto &edit : choice) {
        if (const auto *add = std::get_if<TrackToAdd>(&edit)) {
            return add->rekordbox;
        }
        if (const auto *remove = std::get_if<TrackToRemove>(&edit)) {
            return remove->engine;
        }
        if (const auto *member = std::get_if<MembershipEdit>(&edit)) {
            return member->track;
        }
        if (const auto *metadata = std::get_if<MetadataEdit>(&edit)) {
            return metadata->direction == MetadataEdit::Direction::ToEngine ? metadata->rekordbox : metadata->engine;
        }
        if (const auto *cues = std::get_if<CueEdit>(&edit)) {
            return cues->plan.match.trackA;
        }
        if (const auto *analysis = std::get_if<AnalysisEdit>(&edit)) {
            return analysis->rekordbox;
        }
        if (const auto *move = std::get_if<domain::CueGridMoveEdit>(&edit)) {
            return move->rekordbox;
        }
    }
    return std::nullopt;
}

// The playlist path a conflict is about, from whichever choice names one.
std::string playlistOfChoice(const std::vector<EngineUpdateEdit> &choice)
{
    for (const auto &edit : choice) {
        if (const auto *create = std::get_if<PlaylistCreate>(&edit)) {
            return create->path;
        }
        if (const auto *rename = std::get_if<PlaylistRename>(&edit)) {
            return rename->toPath;
        }
        if (const auto *del = std::get_if<PlaylistDelete>(&edit)) {
            return del->path;
        }
        if (const auto *member = std::get_if<MembershipEdit>(&edit)) {
            return member->playlistPath;
        }
        if (const auto *tag = std::get_if<domain::TagEdit>(&edit)) {
            return domain::tagShown(tag->tag);
        }
    }
    return {};
}


// The track a conflict would take out of Engine when it is only that: a
// track Engine imported from rekordbox that rekordbox no longer lists.
const TrackToRemove *importedRowRemoval(const domain::EngineUpdateConflict &conflict)
{
    if (conflict.header.reason != domain::EngineUpdateReason::NoBaselineImportedRow
        || conflict.rekordboxChoice.size() != 1) {
        return nullptr;
    }
    return std::get_if<TrackToRemove>(&conflict.rekordboxChoice.front());
}

// Per conflict, the Engine playlist it is shown under, "" for its own
// row. A playlist removed or emptied in rekordbox left every one of its
// tracks a conflict of its own, all asking the same question: WHALESHARK2
// showed 308, each with a page of metadata. Each such track goes under
// one Engine playlist that holds it: one rekordbox no longer has if there
// is one, else the one holding most of them; a playlist that would hold
// one track leaves it on its own row.
std::vector<std::string> importedRowGroups(const domain::EngineUpdateProposal &proposal)
{
    std::set<std::string> engineOnly;
    for (const auto &kept : proposal.engineOwnKept) {
        if (kept.engineOnlyPlaylist && !kept.folder) {
            engineOnly.insert(kept.playlistPath);
        }
    }
    std::map<std::string, int> holding;
    for (const auto &conflict : proposal.conflicts) {
        if (const TrackToRemove *removal = importedRowRemoval(conflict)) {
            for (const auto &membership : removal->engine.playlists) {
                ++holding[membership.name];
            }
        }
    }
    std::vector<std::string> groups(proposal.conflicts.size());
    std::map<std::string, int> sizes;
    for (std::size_t i = 0; i < proposal.conflicts.size(); ++i) {
        const TrackToRemove *removal = importedRowRemoval(proposal.conflicts[i]);
        if (!removal) {
            continue;
        }
        const std::string *best = nullptr;
        for (const auto &membership : removal->engine.playlists) {
            const auto rank = [&](const std::string &name) {
                return std::make_tuple(engineOnly.count(name) != 0, holding[name]);
            };
            if (!best || rank(membership.name) > rank(*best)
                || (rank(membership.name) == rank(*best) && membership.name < *best)) {
                best = &membership.name;
            }
        }
        if (best) {
            groups[i] = *best;
            ++sizes[*best];
        }
    }
    for (auto &group : groups) {
        if (!group.empty() && sizes[group] < 2) {
            group.clear();
        }
    }
    return groups;
}

// The details lines (RekordboxExportSyncListModel::details). Plain
// sentences in the data font: "Label: value", one fact a line.

QString bpmText(double bpm)
{
    if (bpm <= 0.0) {
        return QStringLiteral("unknown");
    }
    QString text = QString::number(bpm, 'f', 2);
    while (text.endsWith(QLatin1Char('0'))) {
        text.chop(1);
    }
    if (text.endsWith(QLatin1Char('.'))) {
        text.chop(1);
    }
    return text;
}

QString lengthText(double seconds)
{
    if (seconds <= 0.0) {
        return QStringLiteral("unknown");
    }
    const long long total = std::llround(seconds);
    return QStringLiteral("%1:%2").arg(total / 60).arg(total % 60, 2, 10, QLatin1Char('0'));
}

QString at(double positionMs)
{
    return q(domain::formatCuePosition(positionMs));
}

// "1:07.751", or "loop 1:07.751 to 1:11.751".
QString cuePlace(const domain::CuePoint &cue)
{
    return cue.isLoop ? QStringLiteral("loop %1 to %2").arg(at(cue.positionMs), at(cue.loopEndMs)) : at(cue.positionMs);
}

QString cueName(const domain::CuePoint &cue)
{
    return cue.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("Pad %1").arg(cue.hotCueNumber)
                                                   : QStringLiteral("Memory cue");
}

std::vector<domain::CuePoint> sortedCues(std::vector<domain::CuePoint> cues)
{
    std::stable_sort(cues.begin(), cues.end(), [](const domain::CuePoint &a, const domain::CuePoint &b) {
        const bool aHot = a.kind == domain::CuePoint::Kind::Hot;
        const bool bHot = b.kind == domain::CuePoint::Kind::Hot;
        if (aHot != bHot) {
            return aHot;
        }
        if (aHot && a.hotCueNumber != b.hotCueNumber) {
            return a.hotCueNumber < b.hotCueNumber;
        }
        return a.positionMs < b.positionMs;
    });
    return cues;
}

// Every cue of a set, pads first.
QStringList cueListLines(const std::vector<domain::CuePoint> &cues)
{
    QStringList lines;
    for (const auto &cue : sortedCues(cues)) {
        lines << cueName(cue) + QStringLiteral(": ") + cuePlace(cue);
    }
    if (lines.isEmpty()) {
        lines << QStringLiteral("Cues: none");
    }
    return lines;
}

bool samePlace(const domain::CuePoint &a, const domain::CuePoint &b, double toleranceMs)
{
    return a.isLoop == b.isLoop && std::abs(a.positionMs - b.positionMs) < toleranceMs
        && (!a.isLoop || std::abs(a.loopEndMs - b.loopEndMs) < toleranceMs);
}

// What a cue write changes on its side: each pad that differs, old and
// new, and each memory cue that comes or goes. Colours never count.
QStringList cueChangeLines(const std::vector<domain::CuePoint> &before, const std::vector<domain::CuePoint> &after,
                           double toleranceMs)
{
    QStringList lines;
    std::map<int, const domain::CuePoint *> padsBefore;
    std::map<int, const domain::CuePoint *> padsAfter;
    std::vector<const domain::CuePoint *> memoryBefore;
    std::vector<const domain::CuePoint *> memoryAfter;
    for (const auto &cue : before) {
        if (cue.kind == domain::CuePoint::Kind::Hot) {
            padsBefore.emplace(cue.hotCueNumber, &cue);
        } else {
            memoryBefore.push_back(&cue);
        }
    }
    for (const auto &cue : after) {
        if (cue.kind == domain::CuePoint::Kind::Hot) {
            padsAfter.emplace(cue.hotCueNumber, &cue);
        } else {
            memoryAfter.push_back(&cue);
        }
    }
    std::set<int> pads;
    for (const auto &[pad, cue] : padsBefore) {
        pads.insert(pad);
    }
    for (const auto &[pad, cue] : padsAfter) {
        pads.insert(pad);
    }
    for (int pad : pads) {
        const auto was = padsBefore.find(pad);
        const auto now = padsAfter.find(pad);
        const QString name = QStringLiteral("Pad %1: ").arg(pad);
        if (was != padsBefore.end() && now != padsAfter.end()) {
            if (!samePlace(*was->second, *now->second, toleranceMs)) {
                lines << name + QStringLiteral("was %1, now %2").arg(cuePlace(*was->second), cuePlace(*now->second));
            }
        } else if (now != padsAfter.end()) {
            lines << name + QStringLiteral("new, %1").arg(cuePlace(*now->second));
        } else {
            lines << name + QStringLiteral("%1, cleared").arg(cuePlace(*was->second));
        }
    }
    const auto sortByPlace = [](std::vector<const domain::CuePoint *> &cues) {
        std::sort(cues.begin(), cues.end(), [](const auto *a, const auto *b) { return a->positionMs < b->positionMs; });
    };
    sortByPlace(memoryBefore);
    sortByPlace(memoryAfter);
    const auto findIn = [toleranceMs](const std::vector<const domain::CuePoint *> &cues, const domain::CuePoint &cue) {
        return std::any_of(cues.begin(), cues.end(), [&](const auto *c) { return samePlace(*c, cue, toleranceMs); });
    };
    for (const auto *cue : memoryAfter) {
        if (!findIn(memoryBefore, *cue)) {
            lines << QStringLiteral("Memory cue: new, %1").arg(cuePlace(*cue));
        }
    }
    for (const auto *cue : memoryBefore) {
        if (!findIn(memoryAfter, *cue)) {
            lines << QStringLiteral("Memory cue: %1, cleared").arg(cuePlace(*cue));
        }
    }
    if (lines.isEmpty()) {
        lines << QStringLiteral("Cues: the same places, written again");
    }
    return lines;
}

// The cues a CueEdit writes, on the side it writes them, old and new.
QStringList cueEditLines(const CueEdit &e)
{
    const bool toEngine = e.plan.direction == SyncPlan::Direction::ToB;
    const Track &target = toEngine ? e.plan.match.trackB : e.plan.match.trackA;
    QStringList lines;
    lines << (toEngine ? QStringLiteral("Writes Engine's cues:") : QStringLiteral("Writes rekordbox's cues:"));
    lines << cueChangeLines(target.cues, e.plan.cuesToApply, e.plan.positionToleranceMs);
    if (!e.plan.cuesLeftOut.empty()) {
        lines << q(domain::describeCuesLeftOut(e.plan.cuesLeftOut));
    }
    return lines;
}

QString commentText(const std::string &comment)
{
    return comment.empty() ? QStringLiteral("none") : quotedText(comment);
}

// A track as a catalog has it: what it is and where.
QStringList trackLines(const Track &track, const std::string &stickRoot)
{
    QStringList lines;
    lines << QStringLiteral("Title: ") + q(track.title.empty() ? track.filename : track.title);
    if (!track.artist.empty()) {
        lines << QStringLiteral("Artist: ") + q(track.artist);
    }
    lines << QStringLiteral("File: ") + pathOnStick(track, stickRoot);
    lines << QStringLiteral("BPM: %1, key: %2, length: %3")
                 .arg(bpmText(track.bpm), track.key.empty() ? QStringLiteral("unknown") : q(track.key),
                      lengthText(track.durationSeconds));
    lines << QStringLiteral("Rating: ") + stars(track.rating);
    lines << QStringLiteral("Comment: ") + commentText(track.comment);
    if (track.genreUnread) {
        lines << QStringLiteral("Genre: could not be read");
    } else if (!track.genre.empty()) {
        lines << QStringLiteral("Genre: ") + quotedText(track.genre);
    }
    return lines;
}
}  // namespace

RekordboxExportSyncListModel::RekordboxExportSyncListModel(QObject *parent) : QAbstractListModel(parent) {}

QString RekordboxExportSyncListModel::sectionName(Section section)
{
    return QString::fromLatin1(SectionNames[static_cast<std::size_t>(section)]);
}

std::optional<RekordboxExportSyncListModel::Section> RekordboxExportSyncListModel::sectionFromName(const QString &name)
{
    for (std::size_t i = 0; i < SectionNames.size(); ++i) {
        if (name == QLatin1String(SectionNames[i])) {
            return static_cast<Section>(i);
        }
    }
    return std::nullopt;
}

bool RekordboxExportSyncListModel::writable(Section section)
{
    switch (section) {
    case Section::Playlists:
    case Section::TracksToAdd:
    case Section::TracksToRemove:
    case Section::Membership:
    case Section::MetadataToEngine:
    case Section::CuesToEngine:
    case Section::RestoresToRekordbox:
        return true;
    case Section::Conflicts:
    case Section::EngineOwnKept:
    case Section::EngineOnlyPlaylists:
    case Section::NotAdded:
        break;
    }
    return false;
}

namespace
{
bool g_tickedAtOpening = false;

// Whether a write leaves less on a pad, or no cue point where there was one:
// a cue moved, or another in its place, takes nothing out.
bool takesCuesOut(const std::vector<domain::CuePoint> &has, const std::vector<domain::CuePoint> &gets)
{
    std::map<std::pair<bool, int>, int> left;
    const auto count = [&left](const std::vector<domain::CuePoint> &cues, int by) {
        for (const auto &cue : cues) {
            const bool hot = cue.kind == domain::CuePoint::Kind::Hot;
            left[{hot, hot ? cue.hotCueNumber : 0}] += by;
        }
    };
    count(gets, 1);
    count(has, -1);
    return std::any_of(left.begin(), left.end(), [](const auto &place) { return place.second < 0; });
}

// Whether a write leaves nothing where Engine has a rating, comment or genre.
bool empties(const domain::MetadataEdit &edit)
{
    switch (edit.field) {
    case domain::MetadataEdit::Field::Rating:
        return edit.engine.rating.value_or(0) > 0 && edit.rating.value_or(0) <= 0;
    case domain::MetadataEdit::Field::Comment:
        return !edit.engine.comment.empty() && edit.comment.empty();
    case domain::MetadataEdit::Field::Genre:
        return (!edit.engine.genre.empty() || edit.engine.genreUnread) && edit.genre.empty();
    }
    return true;
}
}

bool RekordboxExportSyncListModel::tickedAtOpening()
{
    return g_tickedAtOpening;
}

void RekordboxExportSyncListModel::setTickedAtOpening(bool ticked)
{
    g_tickedAtOpening = ticked;
}

int RekordboxExportSyncListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant RekordboxExportSyncListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= static_cast<int>(m_rows.size())) {
        return {};
    }
    const Row &row = m_rows[static_cast<std::size_t>(index.row())];
    switch (role) {
    case SectionRole:
        return sectionName(row.section);
    case SectionIndexRole:
        return static_cast<int>(row.section);
    case KindRole:
        return row.kind;
    case KeyRole:
        return q(row.header.key);
    case TitleRole:
        return row.title;
    case ArtistRole:
        return row.artist;
    case DetailRole:
        return row.detail;
    case ReasonRole:
        return q(row.header.reasonText);
    case IsConflictRole:
        return row.section == Section::Conflicts;
    case RekordboxChoiceLabelRole:
        if (!row.group.empty()) {
            return row.groupRekordboxLabel;
        }
        return row.conflict ? q(row.conflict->rekordboxSide) : QString();
    case EngineChoiceLabelRole:
        if (!row.group.empty()) {
            return row.groupEngineLabel;
        }
        return row.conflict ? q(row.conflict->engineSide) : QString();
    case ResolvedSideRole:
        if (row.fromConflictUid >= 0) {
            const int at = rowIndexOfUid(row.fromConflictUid);
            return at >= 0 ? m_rows[static_cast<std::size_t>(at)].resolvedSide : QString();
        }
        return row.resolvedSide;
    case IncludedRole:
        return row.included;
    case DependsOnRole: {
        QStringList keys;
        for (const auto &key : row.header.dependsOn) {
            keys << q(key);
        }
        return keys;
    }
    case StagedRole:
        return row.staged;
    case StagedDescriptionRole:
        return row.stagedDescription;
    case DirectionRole:
        if (row.section == Section::Conflicts) {
            if (answerWaitsOn(row)) {
                return QStringLiteral("waits");  // answered, nothing of it written yet (#128)
            }
            if (row.resolvedSide == QLatin1String("rekordbox")) {
                return QStringLiteral("to Engine");
            }
            if (row.resolvedSide == QLatin1String("engine")) {
                return QStringLiteral("kept");
            }
            return QString();
        }
        return directionOf(row.section);
    case FromConflictRole:
        return row.fromConflictUid >= 0;
    case DetailsRole:
        return detailsOf(row);
    case HasTrackRole:
        return row.hasTrack;
    case ArtworkPathRole:
        return toLocalFileUrl(row.artworkPath);
    case FallbackArtworkPathRole:
        return toLocalFileUrl(row.fallbackArtworkPath);
    case CueSidesRole:
        return cueSidesOf(row);
    case PlayTrackRole:
        return row.playTrack;
    case ChangedSinceChosenRole:
        return row.changedSinceChosen;
    case CanKeepOutRole:
        return canKeepOut(row);
    case KeptOutRole:
        return row.keptOut;
    default:
        return {};
    }
}

QHash<int, QByteArray> RekordboxExportSyncListModel::roleNames() const
{
    return {
        {SectionRole, "section"},
        {SectionIndexRole, "sectionIndex"},
        {KindRole, "kind"},
        {KeyRole, "key"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {DetailRole, "detail"},
        {ReasonRole, "reason"},
        {IsConflictRole, "isConflict"},
        {RekordboxChoiceLabelRole, "rekordboxChoiceLabel"},
        {EngineChoiceLabelRole, "engineChoiceLabel"},
        {ResolvedSideRole, "resolvedSide"},
        {IncludedRole, "included"},
        {PlayTrackRole, "playTrack"},
        {DependsOnRole, "dependsOn"},
        {StagedRole, "staged"},
        {StagedDescriptionRole, "stagedDescription"},
        {DirectionRole, "direction"},
        {FromConflictRole, "fromConflict"},
        {DetailsRole, "details"},
        {HasTrackRole, "hasTrack"},
        {ArtworkPathRole, "artworkPath"},
        {FallbackArtworkPathRole, "fallbackArtworkPath"},
        {CueSidesRole, "cueSides"},
        {ChangedSinceChosenRole, "changedSinceChosen"},
        {CanKeepOutRole, "canKeepOut"},
        {KeptOutRole, "keptOut"},
    };
}

RekordboxExportSyncListModel::Row RekordboxExportSyncListModel::makeRow(Section section, QString kind,
                                                                         const domain::EngineUpdateItemHeader &header)
{
    Row row;
    row.section = section;
    row.kind = std::move(kind);
    row.header = header;
    row.included = writable(section) && header.checkedByDefault && !header.conflict;
    row.uid = m_nextUid++;
    return row;
}

// The row an edit is, in its section, with the CLI's wording for where it
// goes. Not yet numbered (uid) or keyed (planKey).
RekordboxExportSyncListModel::Row RekordboxExportSyncListModel::rowForEdit(const EngineUpdateEdit &edit) const
{
    Row row;
    row.header = headerOf(edit);
    row.edit = edit;
    const std::string &root = m_stickRoot;
    struct Fill
    {
        Row &row;
        const std::string &root;
        void track(const Track &t, const Track *other = nullptr)
        {
            row.title = q(t.title.empty() ? t.filename : t.title);
            row.artist = q(t.artist);
            row.hasTrack = true;
            row.artworkPath = t.artworkPath;
            row.fallbackArtworkPath = other ? other->artworkPath : std::string();
            row.playTrack = SyncPlanListModel::trackMap(t);
        }
        void operator()(const PlaylistCreate &e)
        {
            row.section = Section::Playlists;
            row.kind = e.folder ? QStringLiteral("createFolder") : QStringLiteral("createPlaylist");
            row.title = q(e.path);
            row.detail = QStringLiteral("create %1 %2").arg(e.folder ? QStringLiteral("folder") : QStringLiteral("playlist"),
                                                            quotedText(e.path));
        }
        void operator()(const PlaylistRename &e)
        {
            row.section = Section::Playlists;
            row.kind = QStringLiteral("renamePlaylist");
            row.title = q(e.toPath);
            row.detail = QStringLiteral("rename %1 to %2").arg(quotedText(e.fromPath), quotedText(e.toPath));
        }
        void operator()(const PlaylistDelete &e)
        {
            row.section = Section::Playlists;
            row.kind = e.folder ? QStringLiteral("deleteFolder") : QStringLiteral("deletePlaylist");
            row.title = q(e.path);
            row.detail = QStringLiteral("delete %1 %2 (%3 member(s))")
                             .arg(e.folder ? QStringLiteral("folder") : QStringLiteral("playlist"), quotedText(e.path))
                             .arg(e.engineMembers);
        }
        void operator()(const TrackToAdd &e)
        {
            row.section = Section::TracksToAdd;
            row.kind = QStringLiteral("addTrack");
            track(e.rekordbox);
            row.detail = q(e.stickRelativePath);
        }
        void operator()(const TrackToRemove &e)
        {
            row.section = Section::TracksToRemove;
            row.kind = QStringLiteral("removeTrack");
            track(e.engine);
            row.detail = QStringLiteral("%1, in %2 playlist(s)").arg(pathOnStick(e.engine, root)).arg(e.playlistCount);
        }
        void operator()(const MembershipEdit &e)
        {
            row.section = Section::Membership;
            track(e.track);
            if (e.kind == MembershipEdit::Kind::Remove) {
                row.kind = QStringLiteral("removeMember");
                row.detail = QStringLiteral("take out of %1%2: %3")
                                 .arg(quotedText(e.playlistPath), positionIn(e.track, e.playlistPath),
                                      pathOnStick(e.track, root));
                return;
            }
            row.kind = QStringLiteral("addMember");
            row.detail = QStringLiteral("put into %1%2: %3%4")
                             .arg(quotedText(e.playlistPath), positionIn(e.track, e.playlistPath), pathOnStick(e.track, root),
                                  e.afterPathKey.empty() ? QStringLiteral(", first")
                                                         : QStringLiteral(", after ") + q(e.afterPathKey));
        }
        void operator()(const MetadataEdit &e)
        {
            const bool toEngine = e.direction == MetadataEdit::Direction::ToEngine;
            row.section = toEngine ? Section::MetadataToEngine : Section::RestoresToRekordbox;
            track(toEngine ? e.rekordbox : e.engine, toEngine ? &e.engine : &e.rekordbox);
            if (e.field == MetadataEdit::Field::Rating) {
                row.kind = QStringLiteral("rating");
                row.detail = QStringLiteral("rating: %1").arg(stars(e.rating));
            } else if (e.field == MetadataEdit::Field::Genre) {
                row.kind = QStringLiteral("genre");
                row.detail = QStringLiteral("genre: ") + commentText(e.genre);
            } else {
                row.kind = QStringLiteral("comment");
                row.detail = e.comment.empty() ? QStringLiteral("comment: none")
                                               : QStringLiteral("comment: ") + quotedText(e.comment);
            }
        }
        void operator()(const CueEdit &e)
        {
            const bool toEngine = e.plan.direction == SyncPlan::Direction::ToB;
            row.section = toEngine ? Section::CuesToEngine : Section::RestoresToRekordbox;
            row.kind = QStringLiteral("cues");
            track(e.plan.match.trackA, &e.plan.match.trackB);
            row.detail = SyncPlanListModel::cueSummary(e.plan);
        }
        void operator()(const AnalysisEdit &e)
        {
            // Only an answer: rekordbox's part over Engine's own.
            row.section = Section::MetadataToEngine;
            row.kind = QStringLiteral("analysis");
            track(e.rekordbox, &e.engine);
            row.detail = e.part == AnalysisEdit::Part::Grid ? QStringLiteral("beat grid: rekordbox's")
                                                            : QStringLiteral("waveform: rekordbox's");
        }
        void operator()(const domain::CueGridMoveEdit &e)
        {
            // #236: Engine's cues with rekordbox's grid, over Seabass's.
            row.section = Section::CuesToEngine;
            row.kind = QStringLiteral("cueMove");
            track(e.rekordbox, &e.engine);
            row.detail = cueMoveSummary(e);
        }
        void operator()(const domain::TagEdit &e)
        {
            row.section = Section::Playlists;
            row.kind = QStringLiteral("myTag");
            row.title = q(domain::tagShown(e.tag));
            row.detail = q(domain::tagEditSummary(e));
        }
    };
    std::visit(Fill{row, root}, edit);
    return row;
}

void RekordboxExportSyncListModel::assignPlanKey(Row &row)
{
    const QString prefix = (row.fromConflictUid >= 0 ? QStringLiteral("answer|") : QString()) + sectionName(row.section)
        + QLatin1Char('|') + row.kind + QLatin1Char('|') + q(row.header.key) + QLatin1Char('|');
    row.planKey = prefix + QString::number(m_ordinals[prefix]++);
}

void RekordboxExportSyncListModel::appendEdit(const EngineUpdateEdit &edit)
{
    Row row = rowForEdit(edit);
    row.uid = m_nextUid++;
    row.included = writable(row.section) && row.header.checkedByDefault && !row.header.conflict;
    row.waits = row.header.untickedWithTrack ? Row::Waits::ForTrack : Row::Waits::No;
    assignPlanKey(row);
    m_rows.push_back(std::move(row));
}

void RekordboxExportSyncListModel::setProposal(const domain::EngineUpdateProposal &proposal,
                                               const std::string &stickRoot)
{
    beginResetModel();
    m_rows.clear();
    m_outOfAnswers.clear();
    m_links.reset();
    m_ordinals.clear();
    m_stickRoot = stickRoot;
    // The questions first (Section's order); a group where its first
    // conflict was.
    const std::vector<std::string> groups = importedRowGroups(proposal);
    const std::set<std::string> engineOnly = [&] {
        std::set<std::string> names;
        for (const auto &kept : proposal.engineOwnKept) {
            if (kept.engineOnlyPlaylist) {
                names.insert(kept.playlistPath);
            }
        }
        return names;
    }();
    std::set<std::string> grouped;
    for (std::size_t i = 0; i < proposal.conflicts.size(); ++i) {
        const auto &c = proposal.conflicts[i];
        if (!groups[i].empty()) {
            if (!grouped.insert(groups[i]).second) {
                continue;  // in the group's row, made at its first
            }
            appendImportedRowGroup(proposal, groups, groups[i], engineOnly.count(groups[i]) != 0);
            continue;
        }
        Row row = makeRow(Section::Conflicts, QStringLiteral("conflict"), c.header);
        row.conflict = c;
        // #368: the one genre question is no one track's: its own title,
        // and its tracks named in its details.
        if (c.header.key == domain::UnrecordedGenresItemKey) {
            const std::size_t n = c.rekordboxChoice.size();
            row.title = n == 1 ? QStringLiteral("Genre of 1 track") : QStringLiteral("Genres of %1 tracks").arg(n);
            assignPlanKey(row);
            m_rows.push_back(std::move(row));
            continue;
        }
        std::optional<Track> track = trackOfChoice(c.rekordboxChoice);
        if (!track) {
            track = trackOfChoice(c.engineChoice);
        }
        std::string playlist = playlistOfChoice(c.rekordboxChoice);
        if (playlist.empty()) {
            playlist = playlistOfChoice(c.engineChoice);
        }
        if (track) {
            row.title = q(track->title.empty() ? track->filename : track->title);
            row.hasTrack = true;
            row.playTrack = SyncPlanListModel::trackMap(*track);
            row.artworkPath = track->artworkPath;
            if (const std::optional<Track> other = trackOfChoice(c.engineChoice); other) {
                row.fallbackArtworkPath = other->artworkPath;
            }
            row.artist = q(track->artist);
            row.detail = pathOnStick(*track, stickRoot);
            if (!playlist.empty()) {
                row.detail += QStringLiteral(" in ") + quotedText(playlist);
            }
        } else if (!playlist.empty()) {
            row.title = q(playlist);
            row.detail = quotedText(playlist);
        } else {
            row.title = q(c.pathKey.empty() ? c.header.key : c.pathKey);
        }
        assignPlanKey(row);
        m_rows.push_back(std::move(row));
    }
    for (const auto &e : proposal.playlistsToCreate) {
        appendEdit(e);
    }
    for (const auto &e : proposal.playlistsToRename) {
        appendEdit(e);
    }
    for (const auto &e : proposal.playlistsToDelete) {
        appendEdit(e);
    }
    for (const auto &e : proposal.tags) {
        appendEdit(e);
    }
    for (const auto &e : proposal.tracksToAdd) {
        appendEdit(e);
    }
    for (const auto &e : proposal.tracksToRemove) {
        appendEdit(e);
    }
    for (const auto &e : proposal.membership) {
        appendEdit(e);
    }
    for (const auto &e : proposal.metadataToEngine) {
        appendEdit(e);
    }
    for (const auto &e : proposal.cuesToEngine) {
        appendEdit(e);
    }
    for (const auto &e : proposal.cueMovesToEngine) {
        appendEdit(e);
    }
    for (const auto &e : proposal.restoresToRekordbox) {
        appendEdit(e);
    }
    for (const auto &e : proposal.cuesToRekordbox) {
        appendEdit(e);
    }
    for (const auto &k : proposal.engineOwnKept) {
        if (k.engineOnlyPlaylist) {
            continue;  // their own section, after this one
        }
        Row row = makeRow(Section::EngineOwnKept, QStringLiteral("kept"), k.header);
        if (!k.playlistPath.empty()) {
            row.title = q(k.playlistPath);
            row.detail = quotedText(k.playlistPath);
        } else {
            row.title = q(k.engine.title.empty() ? k.engine.filename : k.engine.title);
            row.hasTrack = true;
            row.artworkPath = k.engine.artworkPath;
            row.artist = q(k.engine.artist);
            row.detail = pathOnStick(k.engine, stickRoot);
        }
        assignPlanKey(row);
        m_rows.push_back(std::move(row));
    }
    for (const auto &k : proposal.engineOwnKept) {
        if (!k.engineOnlyPlaylist) {
            continue;
        }
        Row row = makeRow(Section::EngineOnlyPlaylists, k.folder ? QStringLiteral("engineFolder")
                                                                : QStringLiteral("enginePlaylist"), k.header);
        row.title = q(k.playlistPath);
        row.detail = k.folder ? QStringLiteral("folder")
                              : QString::number(k.trackCount) + (k.trackCount == 1 ? QStringLiteral(" track")
                                                                                   : QStringLiteral(" tracks"));
        assignPlanKey(row);
        m_rows.push_back(std::move(row));
    }
    for (const auto &a : proposal.notAdded) {
        Row row = rowForEdit(a);
        row.section = Section::NotAdded;
        row.kind = QStringLiteral("notAdded");
        row.uid = m_nextUid++;
        row.included = false;
        assignPlanKey(row);
        m_rows.push_back(std::move(row));
    }
    if (!tickedAtOpening()) {
        for (Row &row : m_rows) {
            if (row.included) {
                row.included = false;
                row.waits = waitsAtOpening(row);
            }
        }
    }
    // Held back while the conflicts they depend on are open (#128).
    m_bulk = true;
    const std::set<std::string> open = openConflictKeys();
    setKeysIncluded({open.begin(), open.end()}, false);
    // And the rows a save left alone, now with what the stick holds, which
    // nobody has chosen yet (#425).
    applyChangedMarks();
    m_bulk = false;
    endResetModel();
    emit countsChanged();
}

void RekordboxExportSyncListModel::appendImportedRowGroup(const domain::EngineUpdateProposal &proposal,
                                                          const std::vector<std::string> &groups,
                                                          const std::string &playlist, bool gone)
{
    std::vector<domain::EngineUpdateConflict> members;
    for (std::size_t i = 0; i < proposal.conflicts.size(); ++i) {
        if (groups[i] == playlist) {
            members.push_back(proposal.conflicts[i]);
        }
    }
    const std::string engineName = domain::catalogDisplayName("engine");
    const std::string count = std::to_string(members.size());
    // The group's own key only lists it; staging and the record go by
    // its members' keys.
    domain::EngineUpdateItemHeader header = members.front().header;
    header.key = "group:" + playlist;
    header.rekordboxState.clear();
    header.cueItems.clear();
    header.dependsOn.clear();
    for (const auto &member : members) {
        for (const auto &key : member.header.dependsOn) {
            if (std::find(header.dependsOn.begin(), header.dependsOn.end(), key) == header.dependsOn.end()) {
                header.dependsOn.push_back(key);
            }
        }
    }
    header.reasonText = gone ? std::string(domain::product_names::kRekordbox) + " no longer has this playlist. "
            + engineName + " imported these " + count
            + " tracks from rekordbox, which no longer lists them; no earlier record says whether they were "
              "removed there"
                             : engineName + "'s copy of this playlist holds " + count
            + " tracks rekordbox no longer lists at all. " + engineName
            + " imported them from rekordbox; no earlier record says whether they were removed there";
    Row row = makeRow(Section::Conflicts, QStringLiteral("conflictGroup"), header);
    row.group = std::move(members);
    row.groupPlaylist = playlist;
    row.groupRekordboxLabel = QStringLiteral("Remove these %1 tracks from %2").arg(row.group.size()).arg(q(engineName));
    row.groupEngineLabel = QStringLiteral("Keep them in %1").arg(q(engineName));
    row.title = q(playlist);
    row.detail = QStringLiteral("%1 tracks rekordbox no longer lists").arg(row.group.size());
    assignPlanKey(row);
    m_rows.push_back(std::move(row));
}

std::vector<const domain::EngineUpdateConflict *> RekordboxExportSyncListModel::conflictsOf(const Row &row)
{
    std::vector<const domain::EngineUpdateConflict *> out;
    if (row.conflict) {
        out.push_back(&*row.conflict);
    }
    for (const auto &member : row.group) {
        out.push_back(&member);
    }
    return out;
}

void RekordboxExportSyncListModel::clear()
{
    beginResetModel();
    m_rows.clear();
    m_outOfAnswers.clear();
    m_links.reset();
    endResetModel();
    emit countsChanged();
}

int RekordboxExportSyncListModel::rowIndexOfUid(int uid) const
{
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i].uid == uid) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void RekordboxExportSyncListModel::announceIncluded()
{
    if (m_bulk) {
        return;  // the reset at the end says it all
    }
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1),
                         {IncludedRole, ResolvedSideRole, DirectionRole, DetailsRole, KeptOutRole});
    }
    emit countsChanged();
}

bool RekordboxExportSyncListModel::setIncluded(int rowIndex, bool included)
{
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) {
        return false;
    }
    const Row &start = m_rows[static_cast<std::size_t>(rowIndex)];
    if (start.section == Section::Conflicts) {
        // Ticked only by an answer; unticking takes the answer back.
        return included ? false : clearResolution(rowIndex);
    }
    if (!writable(start.section)) {
        return false;
    }
    const std::string key = start.header.key;
    const bool changed = setKeysIncluded({key}, included);
    if (changed && included) {
        tickWhatWaitsFor({key});
    }
    if (included && !m_changed.isEmpty()) {
        // Taken again: the item itself. What the tick brought along is
        // ticked too, and keeps its mark for the person to see.
        bool forgot = false;
        for (const auto &row : m_rows) {
            if (row.changedSinceChosen && row.included && row.header.key == start.header.key) {
                forgot = m_changed.forget(markKeysOf(row)) || forgot;
            }
        }
        if (forgot) {
            showChangedMarks();
        }
    }
    return changed;
}

const RekordboxExportSyncListModel::Links &RekordboxExportSyncListModel::links() const
{
    if (m_links) {
        return *m_links;
    }
    Links &made = m_links.emplace();
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        const Row &row = visited(i);
        if (row.section == Section::Conflicts) {
            for (const auto *conflict : conflictsOf(row)) {
                made.conflictKeys.insert(conflict->header.key);
            }
        }
        if (!writable(row.section)) {
            continue;
        }
        made.byKey[row.header.key].push_back(i);
        for (const auto *needs : {&row.header.dependsOn, &row.header.dependsOnOneOf}) {
            for (const std::string &key : *needs) {
                if (auto &by = made.neededBy[key]; key != row.header.key && (by.empty() || by.back() != i)) {
                    by.push_back(i);
                }
            }
        }
    }
    return made;
}

const std::vector<std::size_t> &RekordboxExportSyncListModel::rowsOf(const std::string &key) const
{
    static const std::vector<std::size_t> none;
    const auto it = links().byKey.find(key);
    return it == links().byKey.end() ? none : it->second;
}

const std::vector<std::size_t> &RekordboxExportSyncListModel::rowsNeeding(const std::string &key) const
{
    static const std::vector<std::size_t> none;
    const auto it = links().neededBy.find(key);
    return it == links().neededBy.end() ? none : it->second;
}

const RekordboxExportSyncListModel::Row &RekordboxExportSyncListModel::visited(std::size_t at) const
{
    ++m_rowsVisited;
    return m_rows[at];
}

bool RekordboxExportSyncListModel::anyIncluded(const std::vector<std::string> &keys) const
{
    return std::any_of(keys.begin(), keys.end(), [this](const std::string &key) {
        const auto &rows = rowsOf(key);
        return std::any_of(rows.begin(), rows.end(), [this](std::size_t at) { return visited(at).included; });
    });
}

bool RekordboxExportSyncListModel::comesBack(const Row &row)
{
    return row.waits != Row::Waits::No && !row.included && !row.changedSinceChosen && !row.keptOut;
}

RekordboxExportSyncListModel::Row::Waits RekordboxExportSyncListModel::waitsAtOpening(const Row &row)
{
    if (row.header.untickedWithTrack) {
        return Row::Waits::ForTrack;
    }
    return row.header.checkedByDefault && !tickedAtOpening() ? Row::Waits::Offered : Row::Waits::No;
}

RekordboxExportSyncListModel::OwnTick RekordboxExportSyncListModel::needsOwnTick(const Row &row) const
{
    if (!row.edit) {
        return OwnTick::No;
    }
    if (row.header.key.rfind("order:", 0) == 0) {
        return OwnTick::Order;
    }
    if (std::holds_alternative<TrackToRemove>(*row.edit) || std::holds_alternative<PlaylistDelete>(*row.edit)) {
        return OwnTick::TakesOut;
    }
    if (const auto *tag = std::get_if<domain::TagEdit>(&*row.edit)) {
        return domain::tagTakesOut(*tag) ? OwnTick::TakesOut : OwnTick::No;
    }
    // By what is written, not by the reason: a cue row has one for all the
    // changes of its track.
    if (const auto *cues = std::get_if<CueEdit>(&*row.edit)) {
        return cues->plan.direction == SyncPlan::Direction::ToB
                && takesCuesOut(cues->plan.match.trackB.cues, cues->plan.cuesToApply)
            ? OwnTick::TakesOut
            : OwnTick::No;
    }
    if (const auto *words = std::get_if<domain::MetadataEdit>(&*row.edit)) {
        return words->direction == domain::MetadataEdit::Direction::ToEngine && empties(*words) ? OwnTick::TakesOut
                                                                                              : OwnTick::No;
    }
    const auto isPlace = [](const Row &of, MembershipEdit::Kind kind) {
        const auto *place = of.edit ? std::get_if<MembershipEdit>(&*of.edit) : nullptr;
        return place && place->kind == kind;
    };
    if (!isPlace(row, MembershipEdit::Kind::Remove)) {
        return OwnTick::No;
    }
    // Taken out and put back in under one key is a move.
    const auto &same = rowsOf(row.header.key);
    return std::any_of(same.begin(), same.end(),
                       [&](std::size_t at) { return isPlace(visited(at), MembershipEdit::Kind::Add); })
        ? OwnTick::No
        : OwnTick::TakesOut;
}

bool RekordboxExportSyncListModel::comesAlongWith(const Row &row, const std::string &key) const
{
    const auto *place = row.edit ? std::get_if<MembershipEdit>(&*row.edit) : nullptr;
    const bool adds = (place && place->kind == MembershipEdit::Kind::Add)
        || (row.edit && std::holds_alternative<PlaylistCreate>(*row.edit));
    if (!adds || needsOwnTick(row) != OwnTick::No) {
        return false;
    }
    const auto &with = rowsOf(key);
    return std::any_of(with.begin(), with.end(), [this](std::size_t at) {
        const Row &made = visited(at);
        return made.included && made.edit
            && (std::holds_alternative<PlaylistCreate>(*made.edit) || std::holds_alternative<TrackToAdd>(*made.edit));
    });
}

void RekordboxExportSyncListModel::tickWhatWaitsFor(const std::vector<std::string> &keys)
{
    if (!m_links && std::none_of(m_rows.begin(), m_rows.end(), [&keys](const Row &row) {
            const auto &needs = row.header.dependsOn;
            return writable(row.section) && comesBack(row) && std::any_of(needs.begin(), needs.end(), [&keys](const auto &need) {
                return std::find(keys.begin(), keys.end(), need) != keys.end();
            });
        })) {
        return;  // as in setKeysIncluded(): one answer of thousands
    }
    // Whether what a row needs is there or may be ticked with it. One already
    // being asked about says yes: two My Tags that swap names need each other
    // (#369), and it is what else they need that decides.
    std::set<std::string> asking;
    const std::function<bool(const std::string &)> mayBring = [&](const std::string &needed) {
        if (!asking.insert(needed).second) {
            return true;
        }
        const auto &rows = rowsOf(needed);
        const bool may = std::all_of(rows.begin(), rows.end(), [&](std::size_t at) {
            const Row &row = visited(at);
            const auto &needs = row.header.dependsOn;
            // Nobody decided it: a place brings its track, and no playlist.
            const bool undecided = row.waits == Row::Waits::Offered
                && !(row.edit && std::holds_alternative<TrackToAdd>(*row.edit));
            return row.included || (!undecided && comesBack(row) && std::all_of(needs.begin(), needs.end(), mayBring));
        });
        asking.erase(needed);
        return may;
    };
    // What comes back brings what waited for it in turn: a folder its
    // playlists, a playlist its places.
    std::vector<std::string> pending(keys.rbegin(), keys.rend());
    while (!pending.empty()) {
        const std::string key = std::move(pending.back());
        pending.pop_back();
        for (const std::size_t at : rowsNeeding(key)) {
            const Row &row = visited(at);
            const auto &needs = row.header.dependsOn;
            if (row.section == Section::Playlists && row.waits == Row::Waits::ForTrack) {
                continue;  // comes with a track in it; with its folder it would be empty
            }
            if (row.waits == Row::Waits::Offered && !comesAlongWith(row, key)) {
                continue;
            }
            // One by one: a row that waits on an open conflict holds back no
            // other.
            if (comesBack(row) && std::all_of(needs.begin(), needs.end(), mayBring)
                && setKeysIncluded({row.header.key}, true, false)) {
                pending.push_back(row.header.key);
            }
        }
    }
}

namespace
{

void addCueMarkKeys(QStringList &keys, const EngineUpdateEdit &edit)
{
    if (const auto *meta = std::get_if<domain::MetadataEdit>(&edit)) {
        // The one question for unrecorded genres holds one edit per
        // track, each known by its own key: a genre left alone since
        // marks it under that key (#368, #425).
        if (meta->field == domain::MetadataEdit::Field::Genre) {
            keys << q(meta->header.key);
        }
    } else if (const auto *cues = std::get_if<CueEdit>(&edit)) {
        keys << QStringLiteral("cues-of|") + q(cues->pathKey);
    } else if (const auto *move = std::get_if<domain::CueGridMoveEdit>(&edit)) {
        keys << QStringLiteral("cues-of|") + q(move->pathKey);
    }
}

}  // namespace

void RekordboxExportSyncListModel::addMarkKeys(QStringList &keys, const domain::EngineUpdateConflict &conflict)
{
    keys << q(conflict.header.key);
    for (const auto *choice : {&conflict.rekordboxChoice, &conflict.engineChoice}) {
        for (const auto &edit : *choice) {
            addCueMarkKeys(keys, edit);
        }
    }
}

QStringList RekordboxExportSyncListModel::markKeysOf(const Row &row)
{
    QStringList keys{q(row.header.key)};
    if (row.edit) {
        addCueMarkKeys(keys, *row.edit);
    }
    for (const auto *conflict : conflictsOf(row)) {
        addMarkKeys(keys, *conflict);
    }
    return keys;
}

QStringList RekordboxExportSyncListModel::markKeysAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) {
        return {};
    }
    return markKeysOf(m_rows[static_cast<std::size_t>(index)]);
}

bool RekordboxExportSyncListModel::changedSinceChosen(int index) const
{
    return index >= 0 && index < static_cast<int>(m_rows.size())
        && m_rows[static_cast<std::size_t>(index)].changedSinceChosen;
}

void RekordboxExportSyncListModel::showChangedMarks()
{
    bool moved = false;
    for (auto &row : m_rows) {
        const bool marked = !m_changed.isEmpty() && !row.staged
            && (writable(row.section) || row.section == Section::Conflicts) && m_changed.hasAny(markKeysOf(row));
        moved = moved || marked != row.changedSinceChosen;
        row.changedSinceChosen = marked;
    }
    if (m_bulk || !moved) {
        return;
    }
    emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {ChangedSinceChosenRole});
    emit countsChanged();
}

void RekordboxExportSyncListModel::applyChangedMarks()
{
    showChangedMarks();
    std::vector<std::string> keys;
    for (const auto &row : m_rows) {
        if (row.changedSinceChosen && writable(row.section)) {
            keys.push_back(row.header.key);
        }
    }
    if (!keys.empty()) {
        setKeysIncluded(keys, false, false);
        // One already held back for a conflict is the mark's all the same.
        for (auto &row : m_rows) {
            row.untickedByMark = row.untickedByMark || (row.changedSinceChosen && !row.included);
        }
    }
}

std::set<std::string> RekordboxExportSyncListModel::keysLeftOut(bool deletedToo, bool safeOnly) const
{
    std::set<std::string> keys;
    std::vector<std::string> pending;
    const auto add = [&](const std::string &key) {
        if (keys.insert(key).second) {
            pending.push_back(key);
        }
    };
    for (const auto &row : m_rows) {
        // Not one ticked already, by hand or through a row that needs it.
        const bool deleted = deletedToo && writable(row.section)
            && row.header.reason == domain::EngineUpdateReason::DeletedBefore;
        const bool own = safeOnly && writable(row.section) && needsOwnTick(row) != OwnTick::No;
        if ((row.changedSinceChosen || deleted || row.keptOut || own) && !row.included) {
            add(row.header.key);
        }
    }
    if (safeOnly) {
        for (const std::string &key : openConflictKeys()) {
            add(key);
        }
    }
    // Per playlist only deleted tracks are in: the rows in it not left out.
    std::map<std::string, std::size_t> others;
    while (!pending.empty()) {
        const std::string key = std::move(pending.back());
        pending.pop_back();
        for (const std::size_t at : rowsNeeding(key)) {
            const Row &row = visited(at);
            const auto &all = row.header.dependsOn;
            const auto &one = row.header.dependsOnOneOf;
            // As setKeysIncluded() follows them.
            if (std::find(all.begin(), all.end(), key) != all.end()
                || (!one.empty() && one.front() == key && !anyIncluded(one))) {
                add(row.header.key);
            }
        }
        if (!deletedToo) {
            continue;
        }
        for (const std::size_t at : rowsOf(key)) {
            for (const std::string &needed : visited(at).header.dependsOn) {
                const auto &lists = rowsOf(needed);
                const bool onlyDeleted = std::any_of(lists.begin(), lists.end(), [this](std::size_t list) {
                    const Row &row = visited(list);
                    return row.section == Section::Playlists && row.header.forDeletedTrack && !row.included;
                });
                if (onlyDeleted && --others.try_emplace(needed, rowsNeeding(needed).size()).first->second == 0) {
                    add(needed);
                }
            }
        }
    }
    return keys;
}

std::set<std::string> RekordboxExportSyncListModel::openConflictKeys() const
{
    std::set<std::string> keys;
    for (const auto &row : m_rows) {
        if (row.section == Section::Conflicts) {
            for (const auto *conflict : conflictsOf(row)) {
                keys.insert(conflict->header.key);
            }
        }
    }
    for (const auto &row : m_rows) {
        if (writable(row.section) && row.included) {
            keys.erase(row.header.key);
        }
    }
    return keys;
}

bool RekordboxExportSyncListModel::setKeysIncluded(std::vector<std::string> keys, bool included, bool byHand)
{
    const std::set<std::string> chosen(keys.begin(), keys.end());
    if (!m_links && !included) {
        // An answer to a conflict nothing waits on, of which there may be
        // thousands in one go: no need for the links.
        const auto isChosen = [&chosen](const std::string &key) { return chosen.count(key) != 0; };
        if (std::none_of(m_rows.begin(), m_rows.end(), [&](const Row &row) {
                const auto &all = row.header.dependsOn;
                const auto &one = row.header.dependsOnOneOf;
                return writable(row.section) && row.included
                    && (isChosen(row.header.key) || std::any_of(all.begin(), all.end(), isChosen)
                        || std::any_of(one.begin(), one.end(), isChosen));
            })) {
            return false;
        }
    }
    if (included) {
        // What the tick would bring, by dependsOn: nothing of it while it
        // waits on an open conflict, whose answer decides it (#128). An
        // answer's own rows stand for the conflict's key.
        std::vector<std::string> pending = keys;
        std::set<std::string> seen;
        while (!pending.empty()) {
            const std::string key = std::move(pending.back());
            pending.pop_back();
            if (!seen.insert(key).second) {
                continue;
            }
            const auto &rows = rowsOf(key);
            if (rows.empty() && links().conflictKeys.count(key)) {
                return false;
            }
            for (const std::size_t at : rows) {
                const auto &needs = visited(at).header.dependsOn;
                pending.insert(pending.end(), needs.begin(), needs.end());
            }
        }
    }

    bool changed = false;
    std::vector<std::string> pending = std::move(keys);
    std::set<std::string> seen;
    // Unticking: what the unticked rows needed.
    std::set<std::string> maybeLeft;
    while (!pending.empty() || !maybeLeft.empty()) {
        if (pending.empty()) {
            // Brought along and needed by nothing any more: a playlist would
            // be made empty, and a deleted track come back.
            const std::string key = std::move(maybeLeft.extract(maybeLeft.begin()).value());
            const auto &rows = rowsOf(key);
            const auto &needing = rowsNeeding(key);
            if (std::any_of(rows.begin(), rows.end(), [this](std::size_t at) {
                    return visited(at).included && visited(at).brought;
                })
                && std::none_of(needing.begin(), needing.end(), [this](std::size_t at) { return visited(at).included; })) {
                pending.push_back(key);
            } else {
                continue;
            }
        }
        const std::string key = std::move(pending.back());
        pending.pop_back();
        if (!seen.insert(key).second) {
            continue;
        }
        const bool itself = chosen.count(key) != 0;
        // One item: every row of the key goes with it.
        for (const std::size_t at : rowsOf(key)) {
            Row &row = m_rows[at];
            ++m_rowsVisited;
            if (row.included != included) {
                row.included = included;
                row.keptOut = row.keptOut && !included;
                // Brought along, and taken back when nothing needs it: not
                // the person's choice, which stays what it was before.
                if (itself) {
                    row.touched = row.touched || byHand;
                    row.waits = Row::Waits::No;
                } else if (!included && !row.brought) {
                    row.waits = Row::Waits::ForWhatWent;
                }
                row.brought = included && !itself;
                row.untickedByMark = !byHand && !included;
                changed = true;
                if (!included) {
                    maybeLeft.insert(row.header.dependsOn.begin(), row.header.dependsOn.end());
                    maybeLeft.insert(row.header.dependsOnOneOf.begin(), row.header.dependsOnOneOf.end());
                }
            } else if (included && itself) {
                row.brought = false;
            }
            if (included) {
                // Ticking brings what it cannot be applied without.
                pending.insert(pending.end(), row.header.dependsOn.begin(), row.header.dependsOn.end());
                if (const auto &one = row.header.dependsOnOneOf; !one.empty() && !anyIncluded(one)) {
                    pending.push_back(one.front());
                }
            }
        }
        if (included) {
            continue;
        }
        // Unticking takes what cannot be applied without it and, with the
        // last of the rows of which one was enough gone, what needed one.
        for (const std::size_t at : rowsNeeding(key)) {
            const Row &row = visited(at);
            const auto &all = row.header.dependsOn;
            const auto &one = row.header.dependsOnOneOf;
            if (row.included && (std::find(all.begin(), all.end(), key) != all.end()
                                 || (std::find(one.begin(), one.end(), key) != one.end() && !anyIncluded(one)))) {
                pending.push_back(row.header.key);
            }
        }
    }
    if (changed) {
        announceIncluded();
    }
    return changed;
}

const RekordboxExportSyncListModel::Row *RekordboxExportSyncListModel::answerWaitsOn(const Row &row) const
{
    if (row.section != Section::Conflicts || row.resolvedSide.isEmpty()) {
        return nullptr;
    }
    bool writes = false;
    std::vector<std::string> pending;
    std::set<std::string> own;
    for (const auto *conflict : conflictsOf(row)) {
        own.insert(conflict->header.key);
        pending.insert(pending.end(), conflict->header.dependsOn.begin(), conflict->header.dependsOn.end());
    }
    for (const auto &answer : m_rows) {
        if (answer.fromConflictUid != row.uid || !writable(answer.section)) {
            continue;
        }
        if (answer.included) {
            return nullptr;  // something of it is written
        }
        writes = true;
        pending.insert(pending.end(), answer.header.dependsOn.begin(), answer.header.dependsOn.end());
    }
    if (!writes) {
        return nullptr;  // an answer that writes nothing is decided as it is
    }
    // What the answer's rows depend on, followed as a tick follows it
    // (setKeysIncluded), to the first conflict still open.
    std::set<std::string> open = openConflictKeys();
    for (const auto &other : m_rows) {
        if (writable(other.section)) {
            open.erase(other.header.key);
        }
    }
    std::set<std::string> seen;
    while (!pending.empty()) {
        const std::string key = std::move(pending.back());
        pending.pop_back();
        if (own.count(key) || !seen.insert(key).second) {
            continue;
        }
        if (open.count(key)) {
            for (const auto &other : m_rows) {
                if (other.section != Section::Conflicts || other.uid == row.uid) {
                    continue;
                }
                for (const auto *conflict : conflictsOf(other)) {
                    if (conflict->header.key == key) {
                        return &other;
                    }
                }
            }
        }
        for (const auto &other : m_rows) {
            if (writable(other.section) && other.header.key == key) {
                pending.insert(pending.end(), other.header.dependsOn.begin(), other.header.dependsOn.end());
            }
        }
    }
    return nullptr;
}

bool RekordboxExportSyncListModel::canKeepOut(const Row &row)
{
    return writable(row.section) && row.edit && row.fromConflictUid < 0
        && !domain::parseReusedPlaylistItemKey(row.header.key)
        && !std::holds_alternative<domain::CueGridMoveEdit>(*row.edit);
}

bool RekordboxExportSyncListModel::setKeptOut(int rowIndex, bool keptOut)
{
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) {
        return false;
    }
    const Row &start = m_rows[static_cast<std::size_t>(rowIndex)];
    if (!canKeepOut(start) || start.keptOut == keptOut) {
        return false;
    }
    const std::string key = start.header.key;
    if (keptOut) {
        setKeysIncluded({key}, false);
    }
    for (const std::size_t at : rowsOf(key)) {
        Row &row = m_rows[at];
        row.keptOut = keptOut;
        row.waits = keptOut || tickedAtOpening() ? Row::Waits::No : waitsAtOpening(row);
        if (!m_bulk) {
            emit dataChanged(index(static_cast<int>(at)), index(static_cast<int>(at)), {KeptOutRole});
        }
    }
    if (!m_bulk) {
        emit countsChanged();
    }
    return true;
}

void RekordboxExportSyncListModel::showKeptOut(const std::set<std::string> &items)
{
    std::vector<std::string> keys;
    for (const Row &row : m_rows) {
        const auto &cues = row.header.cueItems;
        if (canKeepOut(row)
            && (cues.empty() ? items.count(row.header.key) != 0
                             : std::all_of(cues.begin(), cues.end(),
                                           [&](const auto &cue) { return items.count(cue.key) != 0; }))) {
            keys.push_back(row.header.key);
        }
    }
    if (keys.empty()) {
        return;
    }
    setKeysIncluded(keys, false, false);
    for (const std::string &key : keys) {
        for (const std::size_t at : rowsOf(key)) {
            m_rows[at].keptOut = true;
            m_rows[at].keptOutBefore = true;
            m_rows[at].waits = Row::Waits::No;
        }
    }
    announceIncluded();
}

namespace
{

// Times within a millisecond are one time: Engine stores sample offsets,
// rekordbox whole milliseconds. The colour is carried, never compared.
bool sameCue(const domain::CuePoint &a, const domain::CuePoint &b)
{
    const auto sameTime = [](double x, double y) { return std::abs(x - y) <= 1.0 + 1e-6; };
    return a.kind == b.kind && a.isLoop == b.isLoop
        && (a.kind != domain::CuePoint::Kind::Hot || a.hotCueNumber == b.hotCueNumber)
        && sameTime(a.positionMs, b.positionMs) && (!a.isLoop || sameTime(a.loopEndMs, b.loopEndMs))
        && domain::withoutTrailingNuls(a.comment) == domain::withoutTrailingNuls(b.comment);
}

bool sameCues(const std::vector<domain::CuePoint> &a, const std::vector<domain::CuePoint> &b)
{
    return a.size() == b.size()
        && std::is_permutation(a.begin(), a.end(), b.begin(), b.end(), sameCue);
}

// Notes what an edit is about, as RekordboxExportSyncListModel::Seen has it.
// Never what changes without the item itself: where a new member goes in its
// playlist, or the rating of a track Engine does not have yet.
struct Look
{
    RekordboxExportSyncListModel::Seen &seen;
    // What the same item takes out, by playlist and track: a member taken out
    // and put back is a move, and its new place is what was agreed to.
    const std::set<std::pair<std::uint32_t, std::string>> &takenOut;

    void add(const std::string &text)
    {
        seen.words += std::to_string(text.size()) + ':' + text;
    }
    void add(std::int64_t number) { add(std::to_string(number)); }
    void addSorted(std::vector<std::string> texts)
    {
        std::sort(texts.begin(), texts.end());
        add(static_cast<std::int64_t>(texts.size()));
        for (const auto &text : texts) {
            add(text);
        }
    }

    void operator()(const TrackToAdd &e)
    {
        add("add track");
        add(e.stickRelativePath);
        add(e.rekordbox.title);
        add(e.rekordbox.artist);
    }
    void operator()(const TrackToRemove &e)
    {
        add("remove track");
        add(e.pathKey);
        add(e.engine.title);
        add(e.engine.artist);
        add(domain::effectiveRating(e.engine.rating).value_or(0));
        add(e.engine.comment);
        add(e.engine.genre);
        for (const auto &membership : e.engine.playlists) {
            seen.several.push_back(e.pathKey + '\n' + membership.name);
        }
        seen.cues.push_back(e.engine.cues);
    }
    void operator()(const PlaylistCreate &e)
    {
        add(e.folder ? "create folder" : "create playlist");
        add(e.path);
    }
    void operator()(const PlaylistRename &e)
    {
        add("rename");
        add(e.fromPath);
        add(e.toPath);
        add(e.engineId);
    }
    void operator()(const PlaylistDelete &e)
    {
        add(e.folder ? "delete folder" : "delete playlist");
        add(e.path);
        add(e.engineId);
        add(e.engineMembers);
        addSorted(e.members);
    }
    void operator()(const MembershipEdit &e)
    {
        const bool adds = e.kind == MembershipEdit::Kind::Add;
        add(adds ? "put into" : "take out of");
        add(e.playlistPath);
        add(e.pathKey);
        add(e.bothOrders);
        if (adds && takenOut.count({e.pdbId, e.pathKey})) {
            add(e.afterPathKey);
        }
    }
    void operator()(const MetadataEdit &e)
    {
        const bool toRekordbox = e.direction == MetadataEdit::Direction::ToRekordbox;
        add(toRekordbox ? "to rekordbox" : "to Engine");
        switch (e.field) {
        case MetadataEdit::Field::Rating:
            add("rating");
            add(domain::effectiveRating(e.rekordbox.rating).value_or(0));
            add(domain::effectiveRating(e.engine.rating).value_or(0));
            add(domain::effectiveRating(e.rating).value_or(0));
            if (toRekordbox) {
                add(e.header.reasonText);  // names a third rating, OneLibrary's (#440)
            }
            break;
        case MetadataEdit::Field::Comment:
            add("comment");
            add(e.rekordbox.comment);
            add(e.engine.comment);
            add(e.comment);
            break;
        case MetadataEdit::Field::Genre:
            add("genre");
            add(e.rekordbox.genre);
            add(e.engine.genre);
            add(e.genre);
            break;
        }
    }
    void operator()(const CueEdit &e)
    {
        add(e.plan.direction == SyncPlan::Direction::ToB ? "cues to Engine" : "cues to rekordbox");
        seen.cues.push_back(e.plan.match.trackA.cues);
        seen.cues.push_back(e.plan.match.trackB.cues);
        seen.cues.push_back(e.plan.cuesToApply);
    }
    void operator()(const AnalysisEdit &e)
    {
        add(e.part == AnalysisEdit::Part::Grid ? "beat grid" : "waveform");
        add(e.completesRow ? "whole analysis" : "part");
        add(e.header.rekordboxState);  // of both sides
        add(e.analysisDigest);
    }
    void operator()(const domain::CueGridMoveEdit &e)
    {
        add("cues with the beat grid");
        add(e.header.rekordboxState);  // both grids
        seen.cues.push_back(e.rekordbox.cues);
        seen.cues.push_back(e.engine.cues);
    }
    void operator()(const domain::TagEdit &e)
    {
        add("my tag");
        add(domain::tagShown(e.tag));
        add(e.header.rekordboxState);  // its name in Engine, and the tracks that come and go
        const auto held = [this](const domain::TagEdit &tag) {
            std::vector<std::string> ids;
            for (const std::int64_t id : tag.engineIds) {
                ids.push_back(std::to_string(id));
            }
            addSorted(std::move(ids));
        };
        held(e);
        for (const auto &tag : e.folderOf) {
            held(tag);
        }
    }
};

void lookAt(RekordboxExportSyncListModel::Seen &seen, const std::vector<const EngineUpdateEdit *> &edits)
{
    std::set<std::pair<std::uint32_t, std::string>> takenOut;
    for (const EngineUpdateEdit *edit : edits) {
        if (const auto *out = std::get_if<MembershipEdit>(edit); out && out->kind == MembershipEdit::Kind::Remove) {
            takenOut.emplace(out->pdbId, out->pathKey);
        }
    }
    Look look{seen, takenOut};
    for (const EngineUpdateEdit *edit : edits) {
        std::visit(look, *edit);
    }
    std::sort(seen.several.begin(), seen.several.end());
}

}  // namespace

bool RekordboxExportSyncListModel::Seen::agreedIn(const Seen &before) const
{
    return words == before.words
        && std::equal(cues.begin(), cues.end(), before.cues.begin(), before.cues.end(), sameCues)
        && std::includes(before.several.begin(), before.several.end(), several.begin(), several.end());
}

RekordboxExportSyncListModel::Choice RekordboxExportSyncListModel::choiceOf(const std::string &key, bool yes) const
{
    Choice choice;
    choice.yes = yes;
    std::vector<const EngineUpdateEdit *> edits;
    for (const std::size_t at : rowsOf(key)) {
        const Row &row = m_rows[at];
        if (row.fromConflictUid >= 0 || !row.edit) {
            continue;
        }
        edits.push_back(&*row.edit);
        choice.markKeys << markKeysOf(row);
    }
    lookAt(choice.seen, edits);
    return choice;
}

RekordboxExportSyncListModel::Choice RekordboxExportSyncListModel::choiceOf(
    const domain::EngineUpdateConflict &conflict, bool rekordboxSide)
{
    Choice choice;
    choice.yes = rekordboxSide;
    addMarkKeys(choice.markKeys, conflict);
    // Each track of the one genre question is a change of its own: the rest
    // of them is still what was answered.
    if (conflict.header.key == domain::UnrecordedGenresItemKey) {
        for (const auto *side : {&conflict.rekordboxChoice, &conflict.engineChoice}) {
            for (const auto &edit : *side) {
                Seen one;
                lookAt(one, {&edit});
                choice.seen.several.push_back((side == &conflict.rekordboxChoice ? "rekordbox\n" : "Engine\n")
                                              + headerOf(edit).key + '\n' + one.words);
            }
        }
        std::sort(choice.seen.several.begin(), choice.seen.several.end());
        return choice;
    }
    // What the edits alone may not say: every list of a path that several of
    // rekordbox's playlists share. Not for cues, whose state is exact to the
    // millisecond, nor for a member, whose state names its neighbour.
    if (conflict.header.cueItems.empty() && conflict.header.key.rfind("member:", 0) != 0) {
        choice.seen.words = conflict.header.rekordboxState;
    }
    for (const auto *side : {&conflict.rekordboxChoice, &conflict.engineChoice}) {
        std::vector<const EngineUpdateEdit *> edits;
        for (const auto &edit : *side) {
            edits.push_back(&edit);
        }
        choice.seen.words += side == &conflict.rekordboxChoice ? "\nrekordbox's side\n" : "\nEngine's side\n";
        lookAt(choice.seen, edits);
    }
    return choice;
}

RekordboxExportSyncListModel::Seen RekordboxExportSyncListModel::seenInAnswers(const std::string &key) const
{
    std::vector<const EngineUpdateEdit *> edits;
    for (const std::size_t at : rowsOf(key)) {
        if (m_rows[at].fromConflictUid >= 0 && m_rows[at].edit) {
            edits.push_back(&*m_rows[at].edit);
        }
    }
    Seen seen;
    lookAt(seen, edits);
    return seen;
}

void RekordboxExportSyncListModel::leaveOutOfAnswer(const std::vector<int> &uids)
{
    if (m_outOfAnswers.empty()) {
        return;
    }
    const std::unordered_set<int> added(uids.begin(), uids.end());
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        const Row &row = m_rows[i];
        if (!added.count(row.uid)) {
            continue;
        }
        const auto left = m_outOfAnswers.find(row.header.key);
        if (left == m_outOfAnswers.end()) {
            continue;
        }
        // Used once: from here on the row's own tick says it.
        const bool same = seenInAnswers(row.header.key).agreedIn(left->second);
        m_outOfAnswers.erase(left);
        if (same && row.included) {
            setIncluded(static_cast<int>(i), false);
        }
    }
}

RekordboxExportSyncListModel::Choices RekordboxExportSyncListModel::choices() const
{
    Choices chosen;
    chosen.outOfAnswers = m_outOfAnswers;
    const auto keep = [this](std::map<std::string, Choice> &in, const Row &row, bool yes) {
        if (!in.count(row.header.key)) {
            in.emplace(row.header.key, choiceOf(row.header.key, yes));
        }
    };
    for (const Row &row : m_rows) {
        if (row.section == Section::Conflicts) {
            if (!row.resolvedSide.isEmpty()) {
                for (const auto *conflict : conflictsOf(row)) {
                    chosen.answers.emplace(conflict->header.key,
                                           choiceOf(*conflict, row.resolvedSide == QLatin1String("rekordbox")));
                }
            }
        } else if (writable(row.section) && row.fromConflictUid >= 0) {
            if (row.touched && !row.included) {
                chosen.outOfAnswers.insert_or_assign(row.header.key, seenInAnswers(row.header.key));
            }
        } else if (writable(row.section)) {
            if (row.keptOut) {
                keep(chosen.keptOut, row, false);
            } else if (row.touched) {
                keep(chosen.ticks, row, row.included);
            }
            if (row.waits == Row::Waits::ForWhatWent && !row.included) {
                keep(chosen.waiting, row, true);
            }
            if (row.brought && row.included) {
                keep(chosen.brought, row, true);
            }
        }
    }
    return chosen;
}

bool RekordboxExportSyncListModel::bringsMarked(std::vector<std::string> needs) const
{
    if (m_changed.isEmpty()) {
        return false;
    }
    std::set<std::string> seen;
    while (!needs.empty()) {
        const std::string key = std::move(needs.back());
        needs.pop_back();
        if (!seen.insert(key).second) {
            continue;
        }
        for (const std::size_t at : rowsOf(key)) {
            const Row &row = m_rows[at];
            if (row.included) {
                continue;
            }
            if (row.changedSinceChosen) {
                return true;
            }
            needs.insert(needs.end(), row.header.dependsOn.begin(), row.header.dependsOn.end());
            if (const auto &one = row.header.dependsOnOneOf; !one.empty() && !anyIncluded(one)) {
                needs.push_back(one.front());
            }
        }
    }
    return false;
}

void RekordboxExportSyncListModel::choose(const Choices &chosen)
{
    // One reset and one count: there may be thousands of them.
    beginResetModel();
    m_bulk = true;

    // What is listed now, by key; a row's first one stands for its key.
    std::map<std::string, int> rowOf;
    std::map<std::string, const domain::EngineUpdateConflict *> questionOf;
    std::set<QString> listed;
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        const Row &row = m_rows[i];
        if (row.section == Section::Conflicts) {
            for (const auto *conflict : conflictsOf(row)) {
                questionOf.emplace(conflict->header.key, conflict);
            }
        } else if (writable(row.section) && row.fromConflictUid < 0) {
            rowOf.emplace(row.header.key, static_cast<int>(i));
        } else {
            continue;
        }
        for (const QString &key : markKeysOf(row)) {
            listed.insert(key);
        }
    }
    // First what is about something else now: marked, and not chosen again.
    QStringList changed;
    const auto look = [&](const std::map<std::string, Choice> &kept, bool questions) {
        std::set<std::string> same;
        for (const auto &[key, choice] : kept) {
            const auto row = rowOf.find(key);
            const auto question = questionOf.find(key);
            if (questions ? question != questionOf.end() && choiceOf(*question->second, choice.yes).seen.agreedIn(choice.seen)
                          : row != rowOf.end() && choiceOf(key, choice.yes).seen.agreedIn(choice.seen)) {
                same.insert(key);
            } else if (row != rowOf.end() && m_rows[static_cast<std::size_t>(row->second)].keptOutBefore) {
                // Left out by an earlier save, until rekordbox changes it.
            } else if (row != rowOf.end() || question != questionOf.end()) {
                changed << q(key);
            } else {
                // Cues are listed by the first that differs: under another
                // key now, but of the same track.
                for (const QString &mark : choice.markKeys) {
                    if (listed.count(mark)) {
                        changed << mark;
                    }
                }
            }
        }
        return same;
    };
    const std::set<std::string> sameAnswers = look(chosen.answers, true);
    const std::set<std::string> sameTicks = look(chosen.ticks, false);
    const std::set<std::string> sameKeptOut = look(chosen.keptOut, false);
    const std::set<std::string> sameWaiting = look(chosen.waiting, false);
    look(chosen.brought, false);
    if (!changed.isEmpty()) {
        m_changed.add(changed);
        applyChangedMarks();
    }
    // And what would bring one of those along: found as it is chosen.
    QStringList bringing;

    std::vector<std::pair<int, bool>> answers;
    for (const Row &row : m_rows) {
        // What a save found changed on the stick waits to be chosen anew.
        if (row.section != Section::Conflicts || row.changedSinceChosen) {
            continue;
        }
        // One row may stand for several, fewer now than when it was answered,
        // but never for one that was not.
        const auto conflicts = conflictsOf(row);
        const auto answered = std::find_if(conflicts.begin(), conflicts.end(), [&](const auto *conflict) {
            return chosen.answers.count(conflict->header.key) != 0;
        });
        if (answered == conflicts.end()) {
            continue;
        }
        const bool rekordboxSide = chosen.answers.at((*answered)->header.key).yes;
        std::vector<std::string> needs;
        const bool all = std::all_of(conflicts.begin(), conflicts.end(), [&](const auto *conflict) {
            const auto answer = chosen.answers.find(conflict->header.key);
            const auto &choice = rekordboxSide ? conflict->rekordboxChoice : conflict->engineChoice;
            needs.insert(needs.end(), conflict->header.dependsOn.begin(), conflict->header.dependsOn.end());
            for (const auto &edit : choice) {
                const auto &header = headerOf(edit);
                needs.insert(needs.end(), header.dependsOn.begin(), header.dependsOn.end());
            }
            return answer != chosen.answers.end() && answer->second.yes == rekordboxSide
                && sameAnswers.count(conflict->header.key);
        });
        if (!all || bringsMarked(std::move(needs))) {
            bringing << q(conflicts.front()->header.key);
        } else {
            answers.emplace_back(row.uid, rekordboxSide);
        }
    }
    m_outOfAnswers = chosen.outOfAnswers;
    for (const auto &[uid, rekordboxSide] : answers) {
        resolveConflict(rowIndexOfUid(uid), rekordboxSide);
    }
    // Remembered for the next answer only where that is about several tracks,
    // and one of them would go unnoticed. The answer to any other question is
    // about its one item, and ticks it.
    if (!m_outOfAnswers.empty()) {
        std::set<std::string> amongSeveral;
        for (const Row &row : m_rows) {
            if (row.section != Section::Conflicts) {
                continue;
            }
            for (const auto *conflict : conflictsOf(row)) {
                if (conflict->header.key == domain::UnrecordedGenresItemKey) {
                    for (const auto *side : {&conflict->rekordboxChoice, &conflict->engineChoice}) {
                        for (const auto &edit : *side) {
                            amongSeveral.insert(headerOf(edit).key);
                        }
                    }
                } else if (!row.group.empty()) {
                    amongSeveral.insert(conflict->header.key);
                }
            }
        }
        for (auto it = m_outOfAnswers.begin(); it != m_outOfAnswers.end();) {
            it = amongSeveral.count(it->first) ? std::next(it) : m_outOfAnswers.erase(it);
        }
    }
    // No row comes or goes from here on, but the answers' rows moved these.
    rowOf.clear();
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        if (writable(m_rows[i].section) && m_rows[i].fromConflictUid < 0) {
            rowOf.emplace(m_rows[i].header.key, static_cast<int>(i));
        }
    }
    // What was unticked first: a tick may bring what it needs, and brings
    // nothing the person said no to.
    for (const bool included : {false, true}) {
        for (const std::string &key : sameTicks) {
            const auto row = rowOf.find(key);
            if (chosen.ticks.at(key).yes != included || row == rowOf.end()
                || (included && m_rows[static_cast<std::size_t>(row->second)].changedSinceChosen)) {
                continue;
            }
            if (included && bringsMarked({key})) {
                bringing << q(key);
                continue;
            }
            setIncluded(row->second, included);
            if (!included) {
                for (const std::size_t at : rowsOf(key)) {
                    m_rows[at].waits = Row::Waits::No;
                    m_rows[at].touched = true;
                }
            }
        }
        for (const std::string &key : sameKeptOut) {
            if (const auto row = rowOf.find(key); !included && row != rowOf.end()) {
                setKeptOut(row->second, true);
            }
        }
    }
    for (const std::string &key : sameWaiting) {
        for (const std::size_t at : rowsOf(key)) {
            if (Row &row = m_rows[at]; !row.included && !row.keptOut) {
                row.waits = Row::Waits::ForWhatWent;
            }
        }
    }
    if (!bringing.isEmpty()) {
        m_changed.add(bringing);
        showChangedMarks();
    }
    m_bulk = false;
    endResetModel();
    emit countsChanged();
}

bool RekordboxExportSyncListModel::includeSafe()
{
    const std::set<std::string> leftOut = keysLeftOut(true, true);
    const auto offered = [this](const Row &row) {
        return writable(row.section) && row.fromConflictUid < 0 && row.header.checkedByDefault && !row.included
            && !row.keptOut && needsOwnTick(row) == OwnTick::No;
    };
    std::vector<std::string> keys;
    for (const Row &row : m_rows) {
        if (offered(row) && !leftOut.count(row.header.key)) {
            keys.push_back(row.header.key);
        }
    }
    // Behind an open conflict: with its answer, as if ticked and held back.
    const std::set<std::string> open = openConflictKeys();
    std::vector<std::string> pending(open.begin(), open.end());
    std::set<std::string> held;
    while (!pending.empty()) {
        const std::string key = std::move(pending.back());
        pending.pop_back();
        for (const std::size_t at : rowsNeeding(key)) {
            Row &row = m_rows[at];
            if (!row.changedSinceChosen && offered(row)) {
                row.waits = Row::Waits::ForWhatWent;
                if (held.insert(row.header.key).second) {
                    pending.push_back(row.header.key);
                }
            }
        }
    }
    bool changed = false;
    const bool bulk = std::exchange(m_bulk, true);
    for (const std::string &key : keys) {
        changed = setKeysIncluded({key}, true) || changed;
    }
    m_bulk = bulk;
    if (changed) {
        announceIncluded();
    }
    return changed;
}

QVariantMap RekordboxExportSyncListModel::safeCounts() const
{
    int safe = 0;
    int left = 0;
    int removals = 0;
    int orders = 0;
    const std::set<std::string> leftOut = keysLeftOut(true, true);
    std::set<std::string> orderKeys;
    for (const Row &row : m_rows) {
        if (!writable(row.section) || row.fromConflictUid >= 0) {
            continue;
        }
        switch (needsOwnTick(row)) {
        case OwnTick::TakesOut:
            ++removals;
            break;
        case OwnTick::Order:
            orders += orderKeys.insert(row.header.key).second ? 1 : 0;
            break;
        case OwnTick::No:
            if (row.header.checkedByDefault && !leftOut.count(row.header.key)) {
                ++safe;
                left += row.included ? 0 : 1;
            }
            break;
        }
    }
    return {{QStringLiteral("safe"), safe},
            {QStringLiteral("left"), left},
            {QStringLiteral("removals"), removals},
            {QStringLiteral("orders"), orders}};
}

bool RekordboxExportSyncListModel::selectNone()
{
    m_outOfAnswers.clear();  // nothing is chosen any more, nor unticked
    std::vector<int> answered;
    bool chosen = false;
    for (const Row &row : m_rows) {
        if (row.section == Section::Conflicts && !row.resolvedSide.isEmpty()) {
            answered.push_back(row.uid);
        }
        chosen = chosen || row.included || row.touched || row.keptOut != row.keptOutBefore
            || (writable(row.section) && row.waits == Row::Waits::ForWhatWent);
    }
    if (!chosen && answered.empty()) {
        return false;
    }
    if (!answered.empty()) {
        beginResetModel();
    }
    m_bulk = true;
    for (const int uid : answered) {
        clearResolution(rowIndexOfUid(uid));
    }
    for (Row &row : m_rows) {
        if (!writable(row.section)) {
            continue;
        }
        row.included = false;
        row.touched = false;
        row.brought = false;
        row.keptOut = row.keptOutBefore;
        row.untickedByMark = row.changedSinceChosen;
        row.waits = row.keptOut ? Row::Waits::No : waitsAtOpening(row);
    }
    m_bulk = false;
    if (!answered.empty()) {
        endResetModel();
        emit countsChanged();
    } else {
        announceIncluded();
    }
    return true;
}

void RekordboxExportSyncListModel::setSectionIncluded(Section section, bool included)
{
    if (section == Section::Conflicts) {
        if (included) {
            return;  // a conflict is ticked by its answer, one at a time
        }
        for (int i = static_cast<int>(m_rows.size()) - 1; i >= 0; --i) {
            if (m_rows[static_cast<std::size_t>(i)].section == Section::Conflicts) {
                clearResolution(i);
            }
        }
        return;
    }
    if (!writable(section)) {
        return;
    }
    // A row changed on the stick since it was chosen is looked at on its own
    // (#425), and so are a track the DJ deleted and what would bring either.
    const std::set<std::string> leftOut = included ? keysLeftOut(true) : std::set<std::string>{};
    std::vector<std::string> keys;
    for (const auto &row : m_rows) {
        if (row.section == section && !leftOut.count(row.header.key) && (included || row.included)) {
            keys.push_back(row.header.key);
        }
    }
    if (!included) {
        // A no to all of it, also to what had gone out with something else,
        // whichever section was cleared first.
        for (Row &row : m_rows) {
            if (row.section == section && !row.untickedByMark
                && (row.waits == Row::Waits::ForWhatWent || row.waits == Row::Waits::Offered)) {
                row.waits = Row::Waits::No;
                row.touched = true;
            }
        }
        setKeysIncluded(keys, false);
        return;
    }
    // One by one, as one that waits on an open conflict holds back no other,
    // and announced once.
    bool changed = false;
    const bool bulk = std::exchange(m_bulk, true);
    for (const std::string &key : keys) {
        changed = setKeysIncluded({key}, true) || changed;
    }
    tickWhatWaitsFor(keys);
    m_bulk = bulk;
    if (changed) {
        announceIncluded();
    }
}

int RekordboxExportSyncListModel::endOfSection(Section section) const
{
    int end = 0;
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        if (static_cast<int>(m_rows[i].section) <= static_cast<int>(section)) {
            end = static_cast<int>(i) + 1;
        }
    }
    return end;
}

void RekordboxExportSyncListModel::removeAnswerRows(int conflictUid)
{
    for (int i = static_cast<int>(m_rows.size()) - 1; i >= 0; --i) {
        if (m_rows[static_cast<std::size_t>(i)].fromConflictUid == conflictUid) {
            if (!m_bulk) {
                beginRemoveRows(QModelIndex(), i, i);
            }
            m_rows.erase(m_rows.begin() + i);
            m_links.reset();
            if (!m_bulk) {
                endRemoveRows();
            }
        }
    }
}

void RekordboxExportSyncListModel::insertAnswerRows(const domain::EngineUpdateConflict &conflict, int conflictUid,
                                                    bool rekordboxSide, std::vector<int> &added)
{
    const auto &choice = rekordboxSide ? conflict.rekordboxChoice : conflict.engineChoice;
    std::vector<Row> made;
    made.reserve(choice.size());
    for (const auto &edit : choice) {
        Row row = rowForEdit(edit);
        row.uid = m_nextUid++;
        row.fromConflictUid = conflictUid;
        // An old item's delete under the plan's own key (a reused id, #99)
        // stays an item of its own, so the page stages it before the new
        // item's create and the record reads it as #99's (stageSelected).
        // So does each track of the one genre question (#368): its own
        // genre:<path> key, so a track is ticked, staged and declined on
        // its own.
        if (!domain::parseReusedPlaylistItemKey(row.header.key)
            && conflict.header.key != domain::UnrecordedGenresItemKey) {
            row.header.key = conflict.header.key;
        }
        row.header.checkedByDefault = true;
        row.header.conflict = false;
        for (const auto &key : conflict.header.dependsOn) {
            if (std::find(row.header.dependsOn.begin(), row.header.dependsOn.end(), key) == row.header.dependsOn.end()) {
                row.header.dependsOn.push_back(key);
            }
        }
        if (row.header.reasonText.empty()) {
            row.header.reasonText = conflict.header.reasonText;
        }
        // The conflict's cue items are what its answer decides.
        if (std::holds_alternative<CueEdit>(edit) && !conflict.header.cueItems.empty()) {
            row.header.cueItems = conflict.header.cueItems;
        }
        row.included = false;  // ticked by the caller, with what it depends on
        row.waits = Row::Waits::ForWhatWent;  // or, with that behind an open conflict, once it is answered
        assignPlanKey(row);
        made.push_back(std::move(row));
    }
    // Each at the end of its section, in the choice's order: a block a
    // section, so thousands of rows (one genre question, #368) go in at
    // once and not one by one into the middle.
    std::vector<Section> sections;
    for (const Row &row : made) {
        if (std::find(sections.begin(), sections.end(), row.section) == sections.end()) {
            sections.push_back(row.section);
        }
    }
    for (const Section section : sections) {
        std::vector<Row> block;
        for (Row &row : made) {
            if (row.section == section) {
                block.push_back(std::move(row));
            }
        }
        const int at = endOfSection(section);
        const int count = static_cast<int>(block.size());
        if (!m_bulk) {
            beginInsertRows(QModelIndex(), at, at + count - 1);
        }
        m_rows.insert(m_rows.begin() + at, std::make_move_iterator(block.begin()), std::make_move_iterator(block.end()));
        m_links.reset();
        if (!m_bulk) {
            endInsertRows();
        }
        for (int i = 0; i < count; ++i) {
            added.push_back(m_rows[static_cast<std::size_t>(at + i)].uid);
        }
    }
}

void RekordboxExportSyncListModel::includeAnswerRows(const std::vector<int> &uids)
{
    std::unordered_set<int> wanted(uids.begin(), uids.end());
    std::vector<std::size_t> at;
    bool plain = m_changed.isEmpty();
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
        const Row &row = m_rows[i];
        if (wanted.count(row.uid)) {
            at.push_back(i);
            plain = plain && writable(row.section) && row.header.dependsOn.empty()
                && row.header.dependsOnOneOf.empty();
        }
    }
    if (!plain) {
        // What a tick brings along, or a mark to forget: one by one, by
        // setIncluded's rule.
        for (int uid : uids) {
            setIncluded(rowIndexOfUid(uid), true);
        }
        return;
    }
    // Nothing to bring along and nothing open behind them (an answer's own
    // keys are never an open conflict's): each row ticks with the other
    // rows of its key, in one pass, so thousands of rows (one genre
    // question, #368) do not scan the page once each.
    std::unordered_set<std::string> keys;
    for (std::size_t i : at) {
        keys.insert(m_rows[i].header.key);
    }
    bool changed = false;
    for (Row &row : m_rows) {
        if (writable(row.section) && !row.included && keys.count(row.header.key)) {
            row.included = true;
            row.touched = true;
            row.waits = Row::Waits::No;
            row.untickedByMark = false;
            changed = true;
        }
    }
    if (changed) {
        announceIncluded();
    }
}

bool RekordboxExportSyncListModel::resolveConflict(int rowIndex, bool rekordboxSide)
{
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) {
        return false;
    }
    const Row &at = m_rows[static_cast<std::size_t>(rowIndex)];
    if (at.section != Section::Conflicts) {
        return false;
    }
    // Copied: answering inserts rows, and the row moves.
    std::vector<domain::EngineUpdateConflict> conflicts;
    for (const auto *conflict : conflictsOf(at)) {
        conflicts.push_back(*conflict);
    }
    const bool refusal = std::all_of(conflicts.begin(), conflicts.end(), [](const auto &conflict) {
        return conflict.rekordboxChoice.empty() && conflict.engineChoice.empty();
    });
    if (conflicts.empty() || refusal) {
        return false;  // a refusal: its reason says what to do instead
    }
    const int conflictUid = at.uid;
    // Answered again: chosen, on what the stick holds now.
    if (at.changedSinceChosen && m_changed.forget(markKeysOf(at))) {
        showChangedMarks();
    }
    std::vector<std::string> keys;
    for (const auto &conflict : conflicts) {
        keys.push_back(conflict.header.key);
    }
    removeAnswerRows(conflictUid);
    // What waited on the answer taken back waits again (#128).
    setKeysIncluded(keys, false);

    std::vector<int> added;
    for (const auto &conflict : conflicts) {
        insertAnswerRows(conflict, conflictUid, rekordboxSide, added);
    }
    const int conflictAt = rowIndexOfUid(conflictUid);
    m_rows[static_cast<std::size_t>(conflictAt)].resolvedSide =
        rekordboxSide ? QStringLiteral("rekordbox") : QStringLiteral("engine");
    m_rows[static_cast<std::size_t>(conflictAt)].included = true;
    includeAnswerRows(added);
    // An answer that writes something: the rows that waited for it are ticked
    // (#128), a track's place in a playlist too when its track is, but not
    // those the DJ unticked, under this answer or an earlier one. One that
    // writes nothing leaves them out.
    if (!added.empty()) {
        tickWhatWaitsFor(keys);
        leaveOutOfAnswer(added);
    }
    announceIncluded();
    return true;
}

bool RekordboxExportSyncListModel::clearResolution(int rowIndex)
{
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) {
        return false;
    }
    Row &row = m_rows[static_cast<std::size_t>(rowIndex)];
    if (row.section != Section::Conflicts || row.resolvedSide.isEmpty()) {
        return false;
    }
    const int uid = row.uid;
    std::vector<std::string> keys;
    for (const auto *conflict : conflictsOf(row)) {
        keys.push_back(conflict->header.key);
    }
    row.resolvedSide.clear();
    row.included = false;
    removeAnswerRows(uid);
    // What waited on the answer waits again (#128).
    setKeysIncluded(keys, false);
    announceIncluded();
    return true;
}

std::vector<int> RekordboxExportSyncListModel::answeredByAll(bool rekordboxSide, bool onlyOpen) const
{
    // Not one changed on the stick since it was answered, nor one whose
    // answer would tick such a row (#425) or bring a track the DJ deleted:
    // those wait for an answer of their own.
    const std::set<std::string> leftOut = keysLeftOut(true);
    const auto bringsMarked = [&](const domain::EngineUpdateConflict *conflict) {
        const auto needsMarked = [&](const domain::EngineUpdateItemHeader &header) {
            return std::any_of(header.dependsOn.begin(), header.dependsOn.end(),
                               [&](const std::string &key) { return leftOut.count(key) != 0; });
        };
        const auto &choice = rekordboxSide ? conflict->rekordboxChoice : conflict->engineChoice;
        return !choice.empty()
            && (needsMarked(conflict->header)
                || std::any_of(choice.begin(), choice.end(),
                               [&](const EngineUpdateEdit &edit) { return needsMarked(headerOf(edit)); }));
    };
    const auto writesPlaylists = [&](const domain::EngineUpdateConflict *conflict) {
        const auto &choice = rekordboxSide ? conflict->rekordboxChoice : conflict->engineChoice;
        return std::any_of(choice.begin(), choice.end(), [](const EngineUpdateEdit &edit) {
            return std::holds_alternative<PlaylistCreate>(edit) || std::holds_alternative<PlaylistRename>(edit)
                || std::holds_alternative<PlaylistDelete>(edit) || std::holds_alternative<MembershipEdit>(edit);
        });
    };
    const auto refusal = [](const domain::EngineUpdateConflict *conflict) {
        return conflict->rekordboxChoice.empty() && conflict->engineChoice.empty();
    };
    std::vector<int> uids;
    for (const auto &row : m_rows) {
        if (row.section != Section::Conflicts || row.changedSinceChosen
            || (onlyOpen && !row.resolvedSide.isEmpty())) {
            continue;
        }
        const auto conflicts = conflictsOf(row);
        if (std::all_of(conflicts.begin(), conflicts.end(), refusal)
            || (onlyOpen && std::any_of(conflicts.begin(), conflicts.end(), writesPlaylists))
            || (!leftOut.empty() && std::any_of(conflicts.begin(), conflicts.end(), bringsMarked))) {
            continue;
        }
        uids.push_back(row.uid);
    }
    return uids;
}

void RekordboxExportSyncListModel::resolveAllConflicts(bool rekordboxSide, bool onlyOpen)
{
    const std::vector<int> uids = answeredByAll(rekordboxSide, onlyOpen);
    if (uids.empty()) {
        return;
    }
    beginResetModel();
    m_bulk = true;
    // By uid: every answer inserts rows, though after the conflicts.
    for (int uid : uids) {
        resolveConflict(rowIndexOfUid(uid), rekordboxSide);
    }
    m_bulk = false;
    endResetModel();
    emit countsChanged();
}

void RekordboxExportSyncListModel::clearAllResolutions()
{
    std::vector<int> uids;
    for (const auto &row : m_rows) {
        if (row.section == Section::Conflicts && !row.resolvedSide.isEmpty()) {
            uids.push_back(row.uid);
        }
    }
    if (uids.empty()) {
        return;
    }
    beginResetModel();
    m_bulk = true;
    for (int uid : uids) {
        clearResolution(rowIndexOfUid(uid));
    }
    m_bulk = false;
    endResetModel();
    emit countsChanged();
}

QStringList RekordboxExportSyncListModel::details(int rowIndex) const
{
    if (rowIndex < 0 || rowIndex >= static_cast<int>(m_rows.size())) {
        return {};
    }
    return detailsOf(m_rows[static_cast<std::size_t>(rowIndex)]);
}

// A track's title (and artist) by its pathKey, from the rows that name
// it; the key itself when none does (an Engine member this save leaves
// alone).
QString RekordboxExportSyncListModel::titleByPathKey(const std::string &pathKey) const
{
    for (const auto &row : m_rows) {
        if (!row.edit) {
            continue;
        }
        const Track *track = nullptr;
        if (const auto *member = std::get_if<MembershipEdit>(&*row.edit); member && member->pathKey == pathKey) {
            track = &member->track;
        } else if (const auto *add = std::get_if<TrackToAdd>(&*row.edit); add && add->pathKey == pathKey) {
            track = &add->rekordbox;
        }
        if (track) {
            const QString title = q(track->title.empty() ? track->filename : track->title);
            return track->artist.empty() ? title : title + QStringLiteral(" by ") + q(track->artist);
        }
    }
    return q(pathKey);
}

// One edit, as the lines it writes: a conflict's choices are told with
// these, each under its side.
QStringList RekordboxExportSyncListModel::editLines(const EngineUpdateEdit &edit) const
{
    QStringList lines;
    if (const auto *e = std::get_if<PlaylistCreate>(&edit)) {
        int members = 0;
        for (const auto &row : m_rows) {
            if (row.edit) {
                if (const auto *m = std::get_if<MembershipEdit>(&*row.edit);
                    m && m->kind == MembershipEdit::Kind::Add && m->playlistPath == e->path) {
                    ++members;
                }
            }
        }
        lines << QStringLiteral("Creates %1 %2 on Engine")
                     .arg(e->folder ? QStringLiteral("folder") : QStringLiteral("playlist"), quotedText(e->path));
        if (!e->folder) {
            lines << QStringLiteral("Members added in this save: %1").arg(members);
        }
    } else if (const auto *e = std::get_if<PlaylistRename>(&edit)) {
        lines << QStringLiteral("Renames %1 on Engine").arg(quotedText(e->fromPath));
        lines << QStringLiteral("New name: ") + quotedText(e->toPath);
    } else if (const auto *e = std::get_if<PlaylistDelete>(&edit)) {
        lines << QStringLiteral("Deletes %1 %2 from Engine")
                     .arg(e->folder ? QStringLiteral("folder") : QStringLiteral("playlist"), quotedText(e->path));
        lines << QStringLiteral("Engine members it holds: %1 (the tracks stay in the library)").arg(e->engineMembers);
    } else if (const auto *e = std::get_if<TrackToAdd>(&edit)) {
        lines << QStringLiteral("Adds this track to Engine, as rekordbox has it:");
        lines << trackLines(e->rekordbox, m_stickRoot);
        lines << cueListLines(e->rekordbox.cues);
        lines << (e->rekordbox.artworkPath.empty() ? QStringLiteral("Cover: none") : QStringLiteral("Cover: yes"));
        QStringList joins;
        for (const auto &row : m_rows) {
            if (row.edit && row.included) {
                if (const auto *m = std::get_if<MembershipEdit>(&*row.edit);
                    m && m->kind == MembershipEdit::Kind::Add && m->pathKey == e->pathKey) {
                    joins << QStringLiteral("Joins ") + quotedText(m->playlistPath) + positionIn(m->track, m->playlistPath);
                }
            }
        }
        if (joins.isEmpty()) {
            joins << QStringLiteral("Joins no playlist in this save");
        }
        lines << joins;
    } else if (const auto *e = std::get_if<TrackToRemove>(&edit)) {
        lines << QStringLiteral("Removes this track from Engine's library, as Engine has it:");
        lines << trackLines(e->engine, m_stickRoot);
        lines << QStringLiteral("Cues on Engine: %1").arg(e->engine.cues.size());
        QStringList leaves;
        for (const auto &membership : e->engine.playlists) {
            leaves << QStringLiteral("Leaves ") + quotedText(membership.name);
        }
        if (leaves.isEmpty()) {
            leaves << (e->playlistCount > 0 ? QStringLiteral("Leaves %1 playlist entries").arg(e->playlistCount)
                                            : QStringLiteral("In no Engine playlist"));
        }
        lines << leaves;
        lines << QStringLiteral("The file stays on the stick");
    } else if (const auto *e = std::get_if<MembershipEdit>(&edit)) {
        const QString title = q(e->track.title.empty() ? e->track.filename : e->track.title);
        const QString place = positionIn(e->track, e->playlistPath).trimmed();
        if (e->kind == MembershipEdit::Kind::Add) {
            lines << QStringLiteral("Puts %1 into %2 on Engine").arg(title, quotedText(e->playlistPath));
            lines << QStringLiteral("Position in rekordbox: ") + (place.isEmpty() ? QStringLiteral("unknown") : place);
            lines << (e->afterPathKey.empty() ? QStringLiteral("Goes first in the playlist")
                                              : QStringLiteral("Goes after ") + titleByPathKey(e->afterPathKey));
            if (!e->afterPathKey.empty()) {
                lines << QStringLiteral("If that track is left out, it goes where that track would have gone");
            }
        } else {
            lines << QStringLiteral("Takes %1 out of %2 on Engine").arg(title, quotedText(e->playlistPath));
            if (!place.isEmpty()) {
                lines << QStringLiteral("Position on Engine: ") + place;
            }
            lines << QStringLiteral("The track stays in the library");
        }
        lines << QStringLiteral("File: ") + pathOnStick(e->track, m_stickRoot);
    } else if (const auto *e = std::get_if<MetadataEdit>(&edit)) {
        const bool toEngine = e->direction == MetadataEdit::Direction::ToEngine;
        const Track &target = toEngine ? e->engine : e->rekordbox;
        const QString side = toEngine ? QStringLiteral("Engine's") : QStringLiteral("rekordbox's");
        if (e->field == MetadataEdit::Field::Rating) {
            lines << QStringLiteral("Sets %1 rating").arg(side);
            lines << QStringLiteral("Rating: was %1, now %2").arg(stars(target.rating), stars(e->rating));
        } else if (e->field == MetadataEdit::Field::Genre) {
            lines << QStringLiteral("Sets %1 genre").arg(side);
            lines << QStringLiteral("Genre: was %1, now %2").arg(commentText(target.genre), commentText(e->genre));
        } else {
            lines << QStringLiteral("Sets %1 comment").arg(side);
            lines << QStringLiteral("Comment: was %1, now %2").arg(commentText(target.comment), commentText(e->comment));
        }
    } else if (const auto *e = std::get_if<CueEdit>(&edit)) {
        lines << cueEditLines(*e);
    } else if (const auto *e = std::get_if<domain::CueGridMoveEdit>(&edit)) {
        lines << QStringLiteral("Moves Engine's cue points with rekordbox's beat grid, each to the same beat of it");
        lines << QStringLiteral("Seabass analysed this track, and a rekordbox Export has replaced that analysis "
                                "since: Engine's cue points were set against Seabass's beat grid");
        lines << cueMoveSummary(*e);
        lines << QStringLiteral("Unticked, rekordbox's beat grid is not written either: Engine keeps Seabass's, and "
                                "its cue points stay on it");
        lines << QStringLiteral("Where each cue point was first is recorded, and shown in Cue Origins");
        lines << QStringLiteral("File: ") + pathOnStick(e->engine, m_stickRoot);
    } else if (const auto *e = std::get_if<AnalysisEdit>(&edit)) {
        const bool grid = e->part == AnalysisEdit::Part::Grid;
        lines << (grid ? QStringLiteral("Puts rekordbox's beat grid on Engine in place of Engine's own")
                       : QStringLiteral("Puts rekordbox's waveform on Engine in place of Engine's own"));
        lines << QStringLiteral("Engine's own analysis is kept on the stick first, and can be restored in Beat "
                                "Grids & Waveforms");
        lines << QStringLiteral("File: ") + pathOnStick(e->engine, m_stickRoot);
    } else if (const auto *e = std::get_if<domain::TagEdit>(&edit)) {
        lines << QStringLiteral("In Engine: ") + q(domain::tagEditSummary(*e));
        for (const auto &tag : e->folderOf) {
            lines << q(domain::tagShown(tag.tag)) + QStringLiteral(": ") + q(domain::tagEditSummary(tag));
        }
        for (const auto &member : e->add) {
            lines << QStringLiteral("Puts in ") + q(member.title);
        }
        for (const auto &member : e->remove) {
            lines << QStringLiteral("Takes out ") + q(member.title);
        }
        if (e->deletes) {
            lines << QStringLiteral("The tracks stay in the library");
        }
    }
    return lines;
}

namespace
{

// "2 hot · 1 memory", "no cues": as Sync Cue Points counts a side.
QString describeCueSet(const std::vector<domain::CuePoint> &cues)
{
    int hot = 0;
    int memory = 0;
    for (const auto &cue : cues) {
        (cue.kind == domain::CuePoint::Kind::Hot ? hot : memory) += 1;
    }
    QStringList parts;
    if (hot > 0) {
        parts << QString::number(hot) + QStringLiteral(" hot");
    }
    if (memory > 0) {
        parts << QString::number(memory) + QStringLiteral(" memory");
    }
    return parts.isEmpty() ? QStringLiteral("no cues") : parts.join(QStringLiteral(" · "));
}

QVariantList cueListOf(const std::vector<domain::CuePoint> &cues)
{
    domain::Track carrier;
    carrier.cues = cues;
    return SyncPlanListModel::trackMap(carrier).value(QStringLiteral("cues")).toList();
}

// One copy of the track for the page's strips.
QVariantMap cueSide(const Track &track, bool written, const std::vector<domain::CuePoint> &proposed,
                    const domain::CueChange *change)
{
    QVariantMap side = SyncPlanListModel::trackMap(track);
    QString text = describeCueSet(track.cues);
    if (change) {
        const int gained = change->gainedHot + change->gainedMemory;
        const int dropped = change->droppedHot + change->droppedMemory;
        if (gained > 0) {
            text += QStringLiteral(" · gains ") + QString::number(gained);
        }
        if (dropped > 0) {
            text += QStringLiteral(" · loses ") + QString::number(dropped);
        }
    }
    side.insert(QStringLiteral("cueText"), text);
    side.insert(QStringLiteral("written"), written);
    side.insert(QStringLiteral("proposedCues"), cueListOf(written ? proposed : track.cues));
    return side;
}

// A cue write's two copies, rekordbox's first (the plan's match is
// {rekordbox, Engine}); the copy it writes counts what it gains and loses.
QVariantList cueSidesOfPlan(const SyncPlan &plan)
{
    const bool toEngine = plan.direction == SyncPlan::Direction::ToB;
    const domain::CueChange change = SyncPlanListModel::cueChangeOf(plan);
    return {cueSide(plan.match.trackA, !toEngine, plan.cuesToApply, toEngine ? nullptr : &change),
            cueSide(plan.match.trackB, toEngine, plan.cuesToApply, toEngine ? &change : nullptr)};
}

}  // namespace

QVariantList RekordboxExportSyncListModel::cueSidesOf(const Row &row) const
{
    if (row.conflict) {
        // A cue conflict: both copies as they are; which one the answer
        // writes is the buttons' to say.
        for (const auto *choice : {&row.conflict->rekordboxChoice, &row.conflict->engineChoice}) {
            for (const auto &edit : *choice) {
                if (const auto *cues = std::get_if<CueEdit>(&edit)) {
                    const SyncPlan &plan = cues->plan;
                    return {cueSide(plan.match.trackA, false, {}, nullptr),
                            cueSide(plan.match.trackB, false, {}, nullptr)};
                }
            }
        }
        return {};
    }
    if (!row.edit) {
        return {};
    }
    if (const auto *cues = std::get_if<CueEdit>(&*row.edit)) {
        return cueSidesOfPlan(cues->plan);
    }
    if (const auto *add = std::get_if<TrackToAdd>(&*row.edit);
        add && row.section == Section::TracksToAdd && !add->rekordbox.cues.empty()) {
        return {cueSide(add->rekordbox, false, {}, nullptr)};
    }
    return {};
}

QStringList RekordboxExportSyncListModel::detailsOf(const Row &row) const
{
    QStringList lines;
    const QString why = q(row.header.reasonText);
    if (row.section == Section::Conflicts && !row.group.empty()) {
        // What each button does once, then the tracks one line each: the
        // question is the same for all of them.
        lines << QStringLiteral("Why: ") + why;
        lines << row.groupRekordboxLabel + QStringLiteral(" (rekordbox's side):");
        lines << QStringLiteral("  removes each track from Engine's library and from every Engine playlist; "
                                "the files stay on the stick");
        lines << row.groupEngineLabel + QStringLiteral(" (") + productName(domain::product_names::kEngineDj)
            + QStringLiteral("'s side):");
        lines << QStringLiteral("  writes nothing; Engine keeps what it has");
        lines << QStringLiteral("Tracks:");
        for (const auto &member : row.group) {
            const TrackToRemove *removal = importedRowRemoval(member);
            if (!removal) {
                continue;
            }
            const Track &t = removal->engine;
            QString line = QStringLiteral("  ") + (t.artist.empty() ? QString() : q(t.artist) + QStringLiteral(" - "))
                + q(t.title.empty() ? t.filename : t.title);
            QStringList others;
            for (const auto &membership : t.playlists) {
                if (membership.name != row.groupPlaylist) {  // path-ok: only shown
                    others << quotedText(membership.name);
                }
            }
            if (!others.isEmpty()) {
                line += QStringLiteral(" (also in ") + others.join(QStringLiteral(", ")) + QLatin1Char(')');
            }
            lines << line;
        }
        return lines;
    }
    if (row.section == Section::Conflicts && row.conflict) {
        const auto &c = *row.conflict;
        if (const Row *waitsOn = answerWaitsOn(row)) {
            lines << QStringLiteral("Waits for an answer to ") + quotedText(waitsOn->title.toStdString())
                    + QStringLiteral(" first: nothing of this answer is written until then");
        }
        if (!why.isEmpty()) {
            lines << QStringLiteral("Why: ") + why;
        }
        // Each list headed by its button's label, so what a button does
        // is read under its own words.
        const auto side = [&](const QString &name, const std::string &label,
                              const std::vector<EngineUpdateEdit> &choice) {
            lines << (label.empty() ? name : q(label) + QStringLiteral(" (") + name + QLatin1Char(')'))
                    + QLatin1Char(':');
            if (choice.empty()) {
                lines << QStringLiteral("  writes nothing; Engine keeps what it has");
            }
            // The one genre question (#368): one line a track, naming it.
            if (c.header.key == domain::UnrecordedGenresItemKey) {
                for (const auto &edit : choice) {
                    const auto &m = std::get<MetadataEdit>(edit);
                    const Track &t = m.rekordbox;
                    const QString title = q(t.title.empty() ? t.filename : t.title);
                    lines << QStringLiteral("  ") + (t.artist.empty() ? title : q(t.artist) + QStringLiteral(", ") + title)
                            + QStringLiteral(": was %1, now %2").arg(commentText(m.engine.genre), commentText(m.genre));
                }
                return;
            }
            for (const auto &edit : choice) {
                for (const QString &line : editLines(edit)) {
                    lines << QStringLiteral("  ") + line;
                }
            }
        };
        if (c.rekordboxChoice.empty() && c.engineChoice.empty()) {
            lines << QStringLiteral("Neither side can be written here; the reason says what to do instead");
            return lines;
        }
        side(QStringLiteral("rekordbox's side"), c.rekordboxSide, c.rekordboxChoice);
        side(productName(domain::product_names::kEngineDj) + QStringLiteral("'s side"), c.engineSide, c.engineChoice);
        return lines;
    }
    if (row.section == Section::EngineOnlyPlaylists) {
        lines << QStringLiteral("Only Engine has this; nothing is written, and nothing is removed");
        lines << QStringLiteral("Why: ") + why;
        lines << QStringLiteral("Item: ") + row.title + QStringLiteral(", ") + row.detail;
        return lines;
    }
    if (row.section == Section::EngineOwnKept) {
        lines << QStringLiteral("Kept as Engine has it; nothing is written");
        lines << QStringLiteral("Why: ") + (why.isEmpty() ? QStringLiteral("Engine changed it") : why);
        lines << QStringLiteral("Item: ") + row.detail;
        return lines;
    }
    if (row.section == Section::NotAdded) {
        lines << QStringLiteral("Not added; nothing is written");
        lines << QStringLiteral("Why: ") + why;
        lines << productName(domain::product_names::kRekordbox) + QStringLiteral(" expects: ") + row.detail;
        return lines;
    }
    if (!row.edit) {
        return lines;
    }
    lines << editLines(*row.edit);
    if (row.section == Section::RestoresToRekordbox && !why.isEmpty()) {
        lines << QStringLiteral("Why: ") + why;
    }
    if (row.fromConflictUid >= 0) {
        lines << QStringLiteral("From an answered conflict");
    }
    return lines;
}

QStringList RekordboxExportSyncListModel::rowSections() const
{
    QStringList names;
    names.reserve(static_cast<qsizetype>(m_rows.size()));
    for (const auto &row : m_rows) {
        names << sectionName(row.section);
    }
    return names;
}

QVariantMap RekordboxExportSyncListModel::sectionCounts() const
{
    QVariantMap counts;
    std::array<int, SectionNames.size()> n{};
    for (const auto &row : m_rows) {
        ++n[static_cast<std::size_t>(row.section)];
    }
    for (std::size_t i = 0; i < SectionNames.size(); ++i) {
        counts.insert(QString::fromLatin1(SectionNames[i]), n[i]);
    }
    return counts;
}

QVariantMap RekordboxExportSyncListModel::sectionCheckedCounts() const
{
    QVariantMap counts;
    std::array<int, SectionNames.size()> n{};
    for (const auto &row : m_rows) {
        if (row.included) {
            ++n[static_cast<std::size_t>(row.section)];
        }
    }
    for (std::size_t i = 0; i < SectionNames.size(); ++i) {
        counts.insert(QString::fromLatin1(SectionNames[i]), n[i]);
    }
    return counts;
}

QVariantMap RekordboxExportSyncListModel::sectionLeftOutCounts() const
{
    QVariantMap counts;
    std::array<int, SectionNames.size()> n{};
    const std::set<std::string> leftOut = keysLeftOut(true);
    if (!leftOut.empty()) {
        for (const auto &row : m_rows) {
            if (writable(row.section) && !row.included && leftOut.count(row.header.key)) {
                ++n[static_cast<std::size_t>(row.section)];
            }
        }
    }
    for (std::size_t i = 0; i < SectionNames.size(); ++i) {
        counts.insert(QString::fromLatin1(SectionNames[i]), n[i]);
    }
    return counts;
}

QVariantMap RekordboxExportSyncListModel::summaryCounts() const
{
    int tracksAdded = 0;
    int tracksRemoved = 0;
    int playlistsCreated = 0;
    int playlistsRemoved = 0;
    int playlistsRenamed = 0;
    int myTags = 0;
    int membershipRemoves = 0;
    int ratingsAndComments = 0;
    int cueTracks = 0;
    int backOntoRekordbox = 0;
    std::set<std::string> moved;
    for (const auto &row : m_rows) {
        switch (row.section) {
        case Section::TracksToAdd:
            ++tracksAdded;
            break;
        case Section::TracksToRemove:
            ++tracksRemoved;
            break;
        case Section::Playlists:
            if (row.kind.startsWith(QLatin1String("create"))) {
                ++playlistsCreated;
            } else if (row.kind.startsWith(QLatin1String("delete"))) {
                ++playlistsRemoved;
            } else if (row.kind == QLatin1String("renamePlaylist")) {
                ++playlistsRenamed;
            } else if (row.kind == QLatin1String("myTag")) {
                ++myTags;
            }
            break;
        case Section::Membership:
            if (row.edit) {
                if (const auto *m = std::get_if<domain::MembershipEdit>(&*row.edit)) {
                    moved.insert(m->pathKey);
                    if (m->kind == domain::MembershipEdit::Kind::Remove) {
                        ++membershipRemoves;
                    }
                }
            }
            break;
        case Section::MetadataToEngine:
            ++ratingsAndComments;
            break;
        case Section::CuesToEngine:
            ++cueTracks;
            break;
        case Section::RestoresToRekordbox:
            ++backOntoRekordbox;
            break;
        default:
            break;
        }
    }
    QVariantMap counts;
    counts.insert(QStringLiteral("tracksAdded"), tracksAdded);
    counts.insert(QStringLiteral("tracksRemoved"), tracksRemoved);
    counts.insert(QStringLiteral("tracksMoved"), static_cast<int>(moved.size()));
    counts.insert(QStringLiteral("membershipRemoves"), membershipRemoves);
    counts.insert(QStringLiteral("playlistsCreated"), playlistsCreated);
    counts.insert(QStringLiteral("playlistsRemoved"), playlistsRemoved);
    counts.insert(QStringLiteral("playlistsRenamed"), playlistsRenamed);
    counts.insert(QStringLiteral("myTags"), myTags);
    counts.insert(QStringLiteral("ratingsAndComments"), ratingsAndComments);
    counts.insert(QStringLiteral("cueTracks"), cueTracks);
    counts.insert(QStringLiteral("backOntoRekordbox"), backOntoRekordbox);
    return counts;
}

QVariantMap RekordboxExportSyncListModel::legendTexts(const QVariantMap &counts)
{
    const auto clause = [&](const char *key, const QString &one, const QString &many, const QString &what) {
        const int n = counts.value(QLatin1String(key)).toInt();
        return n <= 0 ? QString() : QString::number(n) + QLatin1Char(' ') + (n == 1 ? one : many) + QLatin1Char(' ') + what;
    };
    const auto join = [](const QStringList &parts) {
        QStringList kept;
        for (const QString &part : parts) {
            if (!part.isEmpty()) {
                kept << part;
            }
        }
        return kept.join(QStringLiteral(", "));
    };
    const QString track = QStringLiteral("track");
    const QString tracks = QStringLiteral("tracks");
    const QString playlist = QStringLiteral("playlist");
    const QString playlists = QStringLiteral("playlists");
    QVariantMap texts;
    texts.insert(QStringLiteral("newTracks"), clause("tracksAdded", track, tracks, QStringLiteral("added")));
    texts.insert(QStringLiteral("newPlaylists"), clause("playlistsCreated", playlist, playlists, QStringLiteral("created")));
    texts.insert(QStringLiteral("changed"),
                 join({clause("tracksMoved", track, tracks, QStringLiteral("moved between playlists")),
                       clause("myTags", QStringLiteral("My Tag"), QStringLiteral("My Tags"), QStringLiteral("changed")),
                       clause("ratingsAndComments", QStringLiteral("rating, comment or genre"),
                              QStringLiteral("ratings, comments and genres"), QStringLiteral("changed")),
                       clause("cueTracks", QStringLiteral("track's cues"), QStringLiteral("tracks' cues"),
                              QStringLiteral("changed")),
                       clause("backOntoRekordbox", QStringLiteral("restore"), QStringLiteral("restores"),
                              QStringLiteral("onto rekordbox"))}));
    texts.insert(QStringLiteral("removed"),
                 join({clause("tracksRemoved", track, tracks, QStringLiteral("removed")),
                       clause("playlistsRemoved", playlist, playlists, QStringLiteral("removed")),
                       clause("membershipRemoves", QStringLiteral("track taken out of a playlist"),
                              QStringLiteral("tracks taken out of playlists"), QString()).trimmed()}));
    texts.insert(QStringLiteral("other"), clause("playlistsRenamed", playlist, playlists, QStringLiteral("renamed")));
    return texts;
}

QVariantMap RekordboxExportSyncListModel::categoryCounts() const
{
    int newTracks = 0;
    int newPlaylists = 0;
    int changed = 0;
    int removed = 0;
    int other = 0;
    for (const auto &row : m_rows) {
        switch (row.section) {
        case Section::TracksToAdd:
            ++newTracks;
            break;
        case Section::TracksToRemove:
            ++removed;
            break;
        case Section::Playlists:
            if (row.kind.startsWith(QLatin1String("create"))) {
                ++newPlaylists;
            } else if (row.kind.startsWith(QLatin1String("delete"))) {
                ++removed;
            } else if (row.kind == QLatin1String("myTag")) {
                ++changed;
            } else {
                ++other;
            }
            break;
        case Section::Membership:
            if (row.kind == QLatin1String("removeMember")) {
                ++removed;
            } else {
                ++changed;
            }
            break;
        case Section::MetadataToEngine:
        case Section::CuesToEngine:
        case Section::RestoresToRekordbox:
            ++changed;
            break;
        case Section::Conflicts:
        case Section::EngineOwnKept:
        case Section::EngineOnlyPlaylists:
        case Section::NotAdded:
            break;
        }
    }
    return {{QStringLiteral("newTracks"), newTracks},
            {QStringLiteral("newPlaylists"), newPlaylists},
            {QStringLiteral("changed"), changed},
            {QStringLiteral("removed"), removed},
            {QStringLiteral("other"), other}};
}

int RekordboxExportSyncListModel::checkedCount() const
{
    return static_cast<int>(
        std::count_if(m_rows.begin(), m_rows.end(), [](const Row &r) { return writable(r.section) && r.included; }));
}

int RekordboxExportSyncListModel::unresolvedConflictCount() const
{
    return static_cast<int>(std::count_if(m_rows.begin(), m_rows.end(), [](const Row &r) {
        return r.section == Section::Conflicts && r.resolvedSide.isEmpty();
    }));
}

int RekordboxExportSyncListModel::openAnswerCount() const
{
    return static_cast<int>(answeredByAll(false, true).size());
}

int RekordboxExportSyncListModel::startCueOverEngineCount() const
{
    // What the row's write does, not the reason it carries: a restore riding
    // with a 0:00 pad carries ExportDropped while the same write puts
    // Engine's cue over the 0:00 one (CueEdit::startCueOverEngine).
    return static_cast<int>(std::count_if(m_rows.begin(), m_rows.end(), [](const Row &r) {
        return r.edit && std::holds_alternative<domain::CueEdit>(*r.edit)
            && std::get<domain::CueEdit>(*r.edit).startCueOverEngine;
    }));
}

QString RekordboxExportSyncListModel::planKeyAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) {
        return {};
    }
    return m_rows[static_cast<std::size_t>(index)].planKey;
}

void RekordboxExportSyncListModel::setStaged(int index, bool staged, const QString &description)
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) {
        return;
    }
    Row &row = m_rows[static_cast<std::size_t>(index)];
    row.staged = staged;
    row.stagedDescription = staged ? description : QString();
    emit dataChanged(this->index(index), this->index(index), {StagedRole, StagedDescriptionRole});
}

void RekordboxExportSyncListModel::setStagedRows(const std::vector<std::pair<std::size_t, QString>> &staged)
{
    clearStaged();
    for (const auto &[at, description] : staged) {
        m_rows[at].staged = true;
        m_rows[at].stagedDescription = description;
    }
    if (!staged.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {StagedRole, StagedDescriptionRole});
    }
}

void RekordboxExportSyncListModel::removePlanAt(int index)
{
    if (index < 0 || index >= static_cast<int>(m_rows.size())) {
        return;
    }
    beginRemoveRows(QModelIndex(), index, index);
    m_rows.erase(m_rows.begin() + index);
    m_links.reset();
    endRemoveRows();
    emit countsChanged();
}

void RekordboxExportSyncListModel::clearStaged()
{
    for (auto &row : m_rows) {
        row.staged = false;
        row.stagedDescription.clear();
    }
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {StagedRole, StagedDescriptionRole});
    }
    if (!m_changed.isEmpty()) {
        // No longer hidden by the staging. The ticks stay, those of marked
        // rows a tick brought along too.
        showChangedMarks();
    }
}

}  // namespace seabass::gui
