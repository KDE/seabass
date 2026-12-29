// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/metadata_restore_proposal_model.hpp"
#include "gui/product_names.hpp"

#include "domain/junk_cue.hpp"

#include <algorithm>

#include "gui/local_file_url.hpp"
#include "gui/metadata_row_text.hpp"

namespace seabass::gui
{

using domain::MetadataRestoreProposal;

namespace
{

QString catalogName(const std::string &format)
{
    if (format == "rekordbox") {
        return QStringLiteral("DeviceLibrary");
    }
    if (format == "onelibrary") {
        return QStringLiteral("OneLibrary");
    }
    if (format == "engine") {
        return productName(domain::product_names::kEngineDj);
    }
    return QString::fromStdString(format);
}

QString analysisNote(const domain::RestoreAnalysisOffer &offer)
{
    using Kind = domain::RestoreAnalysisOffer::Kind;
    const QString grid = offer.seabassGrid ? QStringLiteral("beat grid, made by Seabass,") : QStringLiteral("beat grid");
    const QString from = offer.otherStick.empty()
                             ? QString()
                             : QStringLiteral(" They were backed up from %1.").arg(QString::fromStdString(offer.otherStick));
    QString but;
    if (offer.withoutDetailedWaveforms) {
        but += QStringLiteral(" The detailed waveforms are not in the backup.");
    }
    for (const auto &[format, why] : offer.leftOut) {
        but += QStringLiteral(" Not in %1: %2.").arg(catalogName(format), QString::fromStdString(why));
    }
    switch (offer.kind) {
    case Kind::FillsAGap:
        return QStringLiteral("Its backed-up %1 and waveforms can go back: the stick has lost them, or part of them.")
                   .arg(grid)
               + from + but;
    case Kind::Replaces:
        return QStringLiteral("Its backed-up %1 and waveforms differ from the ones on the stick, and would replace them.")
                   .arg(grid)
               + from + but;
    case Kind::Refused:
        return QStringLiteral("Its backed-up beat grid and waveforms cannot be put back: %1.")
            .arg(QString::fromStdString(offer.refusal));
    case Kind::Nothing:
        break;
    }
    return {};
}

// Why a track cannot be compared, what a restore then does and what to do
// (#661); empty where every library could be read.
QString unreadLibraryNote(const MetadataRestoreProposal &proposal)
{
    if (!proposal.cannotCompare()) {
        return {};
    }
    const QString names = unreadLibraryNames(proposal.librariesUnread);
    return QStringLiteral("Can't be compared: Seabass couldn't read %1, which may have something newer for this track. "
                          "Restoring leaves %1 out, so your libraries may differ afterwards. Read the stick again once "
                          "%1 can be read, or tick this track to restore it anyway.")
        .arg(names);
}

// Why the backed-up grid stays off the track (#453); empty where it goes.
QString gridOverCuesNote(const domain::RestoreAnalysisOffer &offer, bool cuesToo)
{
    using OverCues = domain::RestoreAnalysisOffer::OverCues;
    if (!offer.offered() || offer.overCues(cuesToo) == OverCues::GoesIn) {
        return {};
    }
    if (offer.overCues(cuesToo) == OverCues::CannotTell) {
        return QStringLiteral("Analysis left as it is: it could not be compared with the cue points on the track.");
    }
    return QStringLiteral("Analysis left as it is: the backup's beat grid would move the beat under %1 set on today's grid.")
        .arg(offer.offBeat(cuesToo) == 1 ? QStringLiteral("1 cue point")
                                       : QStringLiteral("%1 cue points").arg(offer.offBeat(cuesToo)));
}

// The row's own answer to it; empty where there is nothing to answer.
QString restoreAnywayText(const domain::RestoreAnalysisOffer &offer, bool cuesToo)
{
    using OverCues = domain::RestoreAnalysisOffer::OverCues;
    if (!offer.offered() || offer.overCues(cuesToo) == OverCues::GoesIn) {
        return {};
    }
    if (offer.overCues(cuesToo) == OverCues::CannotTell) {
        return QStringLiteral("Restore the grid anyway (cue points may end up off the beat)");
    }
    return QStringLiteral("Restore the grid anyway (%1 end up off the beat)")
        .arg(offer.offBeat(cuesToo) == 1 ? QStringLiteral("1 cue point")
                                       : QStringLiteral("%1 cue points").arg(offer.offBeat(cuesToo)));
}

// What becomes of the cues of a library whose analysis file for them is
// not on the stick; empty where every one has it.
QString cueFileNote(const MetadataRestoreProposal &proposal, bool analysesCompared)
{
    QStringList gone;
    bool brought = false;
    bool damaged = false;
    for (const auto &row : proposal.stickTrack.catalogRows) {
        if (proposal.writesRow(row) && proposal.cueFileGone.count(MetadataRestoreProposal::rowKey(row))) {
            gone << catalogName(row.format);
            damaged = damaged || row.cuesDamaged;
            brought = brought || proposal.analysis.bringsCueFile(row.analysisFile);
        }
    }
    gone.removeDuplicates();
    const QString where = metadataSpokenList(gone);
    if (gone.isEmpty() || (!proposal.cuesOffered && !(proposal.cuesConflict && brought))) {
        return {};
    }
    if (!proposal.cuesOffered) {
        return QStringLiteral("%1 gets no cues with its analysis files: the ones this track still has differ from the "
                              "backup's. Sync Cue Points can copy them there.")
            .arg(where);
    }
    if (damaged) {
        return QStringLiteral("The cues cannot go to %1: the analysis file that holds them is damaged.").arg(where);
    }
    if (!proposal.cuesOnlyTo.empty() && brought) {
        return QStringLiteral("%1 lost its cues with its analysis files. The backed-up ones can go back there, "
                              "together with the beat grid and waveforms.")
            .arg(where);
    }
    if (brought) {
        return QStringLiteral("The cues go to %1 only together with the beat grid and waveforms: the analysis file "
                              "that holds them is not on the stick.")
            .arg(where);
    }
    if (proposal.analysis.offered()) {
        return QStringLiteral("The cues cannot go to %1: the analysis file that holds them is neither on the stick nor "
                              "in the backup.")
            .arg(where);
    }
    const QString notThere =
        QStringLiteral("The cues cannot go to %1: the analysis file that holds them is not on the stick.").arg(where);
    return analysesCompared ? notThere
                            : notThere + QStringLiteral(" Backed-up beat grids and waveforms may bring it back.");
}

// "0:10", "0:10.4", "loop at 0:10".
QString cuePlaceText(const domain::CuePoint &cue, int decimals)
{
    const int perSecond = decimals == 0 ? 1 : decimals == 1 ? 10 : 100;
    const int total = static_cast<int>(std::max(cue.positionMs, 0.0) * perSecond / 1000.0 + 0.5);
    const int seconds = total / perSecond;
    QString text = QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
    if (decimals > 0) {
        text += QStringLiteral(".%1").arg(total % perSecond, decimals, 10, QLatin1Char('0'));
    }
    return cue.isLoop ? QStringLiteral("loop at ") + text : text;
}

// "Pad 3: 0:10 in rekordbox, 0:40 in Engine.", for each pad in question.
QString padsNote(const MetadataRestoreProposal &proposal)
{
    if (!proposal.cuesOffered) {
        return {};
    }
    QStringList pads;
    for (const auto &pad : proposal.padsThatDiffer()) {
        // As many decimals as it takes to tell the two apart.
        int decimals = 0;
        while (decimals < 2 && cuePlaceText(pad.rekordbox, decimals) == cuePlaceText(pad.engine, decimals)) {
            ++decimals;
        }
        const QString from = !pad.fromRekordbox ? QStringLiteral("the backup")
            : proposal.rekordboxHas(pad.rekordbox) ? QStringLiteral("rekordbox")
                                                   : QStringLiteral("the backup of rekordbox");
        pads << QStringLiteral("Pad %1: %2 in %3, %4 in Engine.")
                    .arg(pad.rekordbox.hotCueNumber)
                    .arg(cuePlaceText(pad.rekordbox, decimals), from, cuePlaceText(pad.engine, decimals));
    }
    for (const domain::CuePoint &cue : proposal.cuesKeptOutOfEngine()) {
        pads << QStringLiteral("Pad %1 stays empty in Engine: rekordbox has another cue there.").arg(cue.hotCueNumber);
    }
    return pads.join(QLatin1Char(' '));
}

// How many the track has now, for "2 of its 3 cues".
int cuesOnStick(const MetadataRestoreProposal &proposal)
{
    return static_cast<int>(domain::withoutJunkCues(proposal.stickTrack.cues).size());
}

QString analysisOfferName(const domain::RestoreAnalysisOffer &offer)
{
    using Kind = domain::RestoreAnalysisOffer::Kind;
    switch (offer.kind) {
    case Kind::FillsAGap:
        return QStringLiteral("gap");
    case Kind::Replaces:
        return QStringLiteral("replaces");
    case Kind::Refused:
        return QStringLiteral("refused");
    case Kind::Nothing:
        break;
    }
    return {};
}

}  // namespace

QString unreadLibraryNames(const std::set<std::string> &formats)
{
    QStringList names;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        if (formats.count(format) != 0) {
            names << catalogName(format);
        }
    }
    return metadataSpokenList(names);
}

QString restoreSummaryFor(const MetadataRestoreProposal &proposal, int copiesOnStick, bool analysesCompared)
{
    // Staging writes one change per catalog row; with none there is
    // nothing it can write, whatever the store has.
    if (proposal.stickTrack.catalogRows.empty()) {
        return QStringLiteral("Nothing can be restored to this track: no catalog on the stick lists it.");
    }
    QStringList catalogs;
    // A comment needs a catalog that can grow one; export.pdb cannot.
    QStringList commentCatalogs;
    const bool withAnalysis = proposal.analysis.offered();
    const auto &rows = proposal.stickTrack.catalogRows;
    const bool rekordboxCues = std::any_of(rows.begin(), rows.end(), [&](const domain::CatalogRowRef &row) {
        return row.format != "engine" && proposal.cuesGoTo(row, withAnalysis);
    });
    const bool cuesGo = proposal.cuesOffered && std::any_of(rows.begin(), rows.end(), [&](const domain::CatalogRowRef &row) {
        return proposal.cuesGoTo(row, withAnalysis);
    });
    for (const auto &row : rows) {
        const QString name = catalogName(row.format);
        const bool written = proposal.ratingOffered || proposal.commentOffered
                             || (row.format == "engine" ? proposal.cuesGoTo(row, withAnalysis) || proposal.genreOffered
                                                        : rekordboxCues);
        if (written && !catalogs.contains(name)) {
            catalogs << name;
        }
        if (row.format != "rekordbox" && !commentCatalogs.contains(name)) {
            commentCatalogs << name;
        }
    }
    const bool commentHasSomewhereToGo = !commentCatalogs.isEmpty();

    const std::vector<domain::CuePoint> replaced = cuesGo ? proposal.cuesReplaced() : std::vector<domain::CuePoint>{};
    // What goes on the track; what goes from it is a sentence of its own.
    QStringList what;
    if (cuesGo) {
        what << metadataCounted(proposal.cuesWritten(), "cue");
    }
    if (proposal.ratingOffered && proposal.rating) {
        what << (*proposal.rating == 0   ? QStringLiteral("a zero-star rating")
                 : *proposal.rating == 1 ? QStringLiteral("a 1-star rating")
                                         : QStringLiteral("a %1-star rating").arg(*proposal.rating));
    }
    if (proposal.commentOffered && commentHasSomewhereToGo) {
        what << QStringLiteral("a comment");
    }
    if (proposal.genreOffered) {
        what << QStringLiteral("the genre “%1”").arg(QString::fromStdString(proposal.genre).simplified());
    }

    QString text;
    if (what.isEmpty() && proposal.analysis.offered()) {
        text = analysisNote(proposal.analysis);
    } else if (what.isEmpty() && !proposal.padsOpen()) {
        text = QStringLiteral("Restoring writes nothing to this track.");
    } else if (!what.isEmpty()) {
        text = QStringLiteral("Restoring puts %1 from the backup on this track").arg(metadataSpokenList(what));
        text += catalogs.isEmpty() ? QStringLiteral(".") : QStringLiteral(", in %1.").arg(metadataSpokenList(catalogs));
    }
    if (proposal.padsOpen()) {
        text = QStringList{text, padsNote(proposal), QStringLiteral("The cues go back once you choose one.")}
                   .join(QLatin1Char(' '))
                   .trimmed();
    }
    if (const QString gone = metadataReplacesNote(proposal.replaced(withAnalysis), cuesOnStick(proposal),
                                                  QStringLiteral("Replaced on the stick"));
        !gone.isEmpty()) {
        text += QLatin1Char(' ') + gone;
    }
    if (const QString note = unreadLibraryNote(proposal); !note.isEmpty()) {
        text += QLatin1Char(' ') + note;
    }
    if (const auto loops = std::count_if(replaced.begin(), replaced.end(), [](const domain::CuePoint &cue) { return cue.isLoop; }); loops > 0) {
        text += loops == 1 ? QStringLiteral(" One of the cues replaced is a loop.")
                           : QStringLiteral(" %1 of the cues replaced are loops.").arg(loops);
    }
    if (const int over = cuesGo ? proposal.startCuesReplaced() : 0; over > 0) {
        text += over == 1 ? QStringLiteral(" One of the cues restored goes over a cue in the track's first second.")
                              : QStringLiteral(" %1 of the cues restored go over cues in the track's first second.").arg(over);
    }
    if (cuesGo && proposal.replacesUnreadCues(withAnalysis)) {
        text += QStringLiteral(" One of its cue lists on the stick could not be read. Cues added to that one after the "
                               "backup are replaced.");
    }
    if (const QString note = cueFileNote(proposal, analysesCompared); !note.isEmpty()) {
        text += QLatin1Char(' ') + note;
    }
    if (proposal.commentOffered && commentHasSomewhereToGo && catalogs.contains(QStringLiteral("DeviceLibrary"))) {
        text += QStringLiteral(" The comment goes only to %1: DeviceLibrary has no room for one.")
                    .arg(metadataSpokenList(commentCatalogs));
    }
    if (proposal.commentOffered && !commentHasSomewhereToGo) {
        text += QStringLiteral(" Its comment stays behind: DeviceLibrary has no room to add one.");
    }
    const QString engineName = catalogName("engine");
    if (proposal.genreOffered && catalogs.size() > 1) {
        text += QStringLiteral(" The genre goes only to %1.").arg(engineName);
    }
    if (proposal.genreToSync) {
        text += QStringLiteral(" The genre in the backup stays out of %1, as rekordbox has another: Sync after rekordbox "
                               "Export can bring rekordbox's genre.")
                    .arg(engineName);
    }
    if (copiesOnStick > 1) {
        const int others = copiesOnStick - 1;
        text += others == 1
            ? QStringLiteral(" The same stored track also matches 1 other track on this stick, which has its own row.")
            : QStringLiteral(" The same stored track also matches %1 other tracks on this stick, each with its own row.")
                  .arg(others);
    }
    return text;
}

// ---- model ----------------------------------------------------------

RestoreProposalListModel::RestoreProposalListModel(QObject *parent) : QAbstractListModel(parent) {}

int RestoreProposalListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_visible.size());
}

QHash<int, QByteArray> RestoreProposalListModel::roleNames() const
{
    return {
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {FilenameRole, "filename"},
        {RelativePathRole, "relativePath"},
        {DurationTextRole, "durationText"},
        {CueCountRole, "cueCount"},
        {CuesAddedRole, "cuesAdded"},
        {CuesReplacedRole, "cuesReplaced"},
        {CueSummaryRole, "cueSummary"},
        {FillsAGapRole, "fillsAGap"},
        {ConflictRole, "conflict"},
        {CuesOfferedRole, "cuesOffered"},
        {StoredIdRole, "storedId"},
        {RatingRole, "rating"},
        {CommentRole, "comment"},
        {StoredFromRole, "storedFrom"},
        {ArtworkUrlRole, "artworkUrl"},
        {RestoreSummaryRole, "restoreSummary"},
        {StagedRole, "staged"},
        {CuesRole, "cues"},
        {DurationMsRole, "durationMs"},
        {ChangedSinceChosenRole, "changedSinceChosen"},
        {PlaylistNamesRole, "playlistNames"},
        {AnalysisOfferRole, "analysisOffer"},
        {AnalysisStagedRole, "analysisStaged"},
        {SeabassGridRole, "seabassGrid"},
        {AnalysisNoteRole, "analysisNote"},
        {OffersMetadataRole, "offersMetadata"},
        {TickableRole, "tickable"},
        {PadsNoteRole, "padsNote"},
        {PadsFromRole, "padsFrom"},
        {PadsAnswerRole, "padsAnswer"},
        {ReplacesTextRole, "replacesText"},
        {ReplacesNoteRole, "replacesNote"},
        {LeftBySelectAllRole, "leftBySelectAll"},
        {GridOverCuesNoteRole, "gridOverCuesNote"},
        {RestoreAnywayTextRole, "restoreAnywayText"},
        {GridOverCuesAnsweredRole, "gridOverCuesAnswered"},
    };
}

QVariant RestoreProposalListModel::data(const QModelIndex &index, int role) const
{
    const int source = sourceIndexOfRow(index.row());
    if (source < 0) {
        return {};
    }
    const auto &proposal = m_proposals[static_cast<std::size_t>(source)];
    switch (role) {
    case TitleRole:
        return QString::fromStdString(proposal.stickTrack.title);
    case ArtistRole:
        return QString::fromStdString(proposal.stickTrack.artist);
    case FilenameRole:
        return QString::fromStdString(proposal.stickTrack.filename);
    case RelativePathRole:
        // The stick's own path, which is absolute, and the only one a
        // proposal has: the stored side deliberately carries no path at
        // all (MetadataStore::readAll). The row this fills is labelled
        // "File" rather than anything promising a relative one.
        return QString::fromStdString(proposal.stickTrack.filePath);
    case DurationTextRole:
        return metadataDurationText(proposal.stickTrack.durationSeconds);
    case CueSummaryRole:
        return metadataCueSummary(proposal.cuesShown());
    case StoredFromRole:
        return QString::fromStdString(proposal.storedFrom);
    case ArtworkUrlRole:
        // The store's own copy of the cover, not the stick's. On the
        // stick this page is aimed at -- one that has lost its metadata
        // -- the stick's copy is exactly what is missing.
        return toLocalFileUrl(proposal.artworkPath);
    case CueCountRole:
        return proposal.cuesWritten();
    case CuesAddedRole:
        return proposal.cuesAdded();
    case CuesReplacedRole:
        return static_cast<int>(proposal.cuesReplaced().size());
    case ReplacesTextRole: {
        QStringList text{metadataReplacesText(proposal.replaced(proposal.analysis.offered()))};
        if (proposal.cannotCompare()) {
            text << QStringLiteral("can't be compared");
        }
        text.removeAll(QString());
        return text.join(QStringLiteral(", "));
    }
    case ReplacesNoteRole:
        return QStringList{metadataReplacesNote(proposal.replaced(proposal.analysis.offered()), cuesOnStick(proposal),
                                                QStringLiteral("Restoring replaces what the stick has"),
                                                QStringLiteral(" Select All leaves this track for you to tick.")),
                           unreadLibraryNote(proposal)}
            .join(QLatin1Char(' '))
            .trimmed();
    case LeftBySelectAllRole: {
        const bool withAnalysis = proposal.analysis.offered();
        return proposal.replaced(withAnalysis).conflict || proposal.replacesUnreadCues(withAnalysis)
            || changedSinceChosen(source);
    }
    case FillsAGapRole:
        return proposal.cuesFillAGap;
    case ConflictRole:
        return proposal.cuesConflict;
    case CuesOfferedRole:
        return proposal.cuesOffered;
    case StoredIdRole:
        return QString::fromStdString(proposal.storedId);
    case RatingRole:
        // -1 when this restore offers no rating, so a row can tell "no
        // rating on offer" from "zero stars on offer".
        return proposal.ratingOffered && proposal.rating ? *proposal.rating : -1;
    case CommentRole:
        return proposal.commentOffered ? QString::fromStdString(proposal.comment) : QString();
    case RestoreSummaryRole: {
        const auto copies = m_copiesByStoredId.find(proposal.storedId);
        return restoreSummaryFor(proposal, copies == m_copiesByStoredId.end() ? 1 : copies->second,
                                 m_analysesCompared);
    }
    case StagedRole:
        return proposal.ticksMetadata() ? isMetadataStaged(source) : isAnalysisStaged(source);
    case AnalysisOfferRole:
        return analysisOfferName(proposal.analysis);
    case AnalysisStagedRole:
        return isAnalysisStaged(source);
    case SeabassGridRole:
        return proposal.analysis.offered() && proposal.analysis.seabassGrid;
    case AnalysisNoteRole:
        return QStringList{analysisNote(proposal.analysis), cueFileNote(proposal, m_analysesCompared)}.join(QLatin1Char(' ')).trimmed();
    case OffersMetadataRole:
        return proposal.ticksMetadata();
    case TickableRole:
        return proposal.ticksMetadata() ? proposal.metadataCanBeTicked(isAnalysisStaged(source))
                                        : proposal.analysis.offered() && !proposal.analysis.leftOverCues(cuesGoWithGrid(source));
    case GridOverCuesNoteRole:
        return gridOverCuesNote(proposal.analysis, cuesGoWithGrid(source));
    case RestoreAnywayTextRole:
        return restoreAnywayText(proposal.analysis, cuesGoWithGrid(source));
    case GridOverCuesAnsweredRole:
        return proposal.analysis.answerHolds(cuesGoWithGrid(source));
    case PadsNoteRole:
        return padsNote(proposal);
    case PadsFromRole: {
        const auto pads = proposal.padsThatDiffer();
        return std::all_of(pads.begin(), pads.end(), [](const auto &pad) { return pad.fromRekordbox; })
            ? QStringLiteral("rekordbox")
            : QStringLiteral("the backup");
    }
    case PadsAnswerRole:
        return proposal.answer == MetadataRestoreProposal::PadAnswer::Open     ? QString()
            : proposal.answer == MetadataRestoreProposal::PadAnswer::Rekordbox ? QStringLiteral("backup")
                                                                               : QStringLiteral("engine");
    case CuesRole:
        return metadataCueList(proposal.cuesOffered ? proposal.cuesShown() : proposal.stickTrack.cues);
    case DurationMsRole:
        return proposal.stickTrack.durationSeconds * 1000.0;
    case ChangedSinceChosenRole:
        return changedSinceChosen(source);
    case PlaylistNamesRole: {
        QStringList names;
        for (const auto &name : domain::restorePlaylistsOf(proposal)) {
            names << QString::fromStdString(name);
        }
        return names.join(QStringLiteral(", "));
    }
    default:
        return {};
    }
}

void RestoreProposalListModel::setProposals(std::vector<MetadataRestoreProposal> proposals)
{
    beginResetModel();
    m_proposals = std::move(proposals);
    m_stagedChanges.assign(m_proposals.size(), QStringList());
    m_stagedCount = 0;
    m_stagedChangeCount = 0;
    recountCopies();
    rebuildVisible();
    endResetModel();
}

void RestoreProposalListModel::rebuildVisible()
{
    m_visible.clear();
    m_visible.reserve(m_proposals.size());
    m_scopedCount = 0;
    const QString needle = m_filter.trimmed().toLower();
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (!domain::proposalInRestoreScope(m_proposals[i], m_scope)) {
            continue;
        }
        m_scopedCount++;
        if (needle.isEmpty()) {
            m_visible.push_back(static_cast<int>(i));
            continue;
        }
        const auto &track = m_proposals[i].stickTrack;
        // The same three fields the browse list searches, so one search
        // term means the same thing on both pages.
        const QString haystack = (QString::fromStdString(track.title) + QLatin1Char('\n')
                                  + QString::fromStdString(track.artist) + QLatin1Char('\n')
                                  + QString::fromStdString(track.filename))
                                     .toLower();
        if (haystack.contains(needle)) {
            m_visible.push_back(static_cast<int>(i));
        }
    }
}

void RestoreProposalListModel::setFilter(const QString &text)
{
    if (m_filter == text) {
        return;
    }
    beginResetModel();
    m_filter = text;
    rebuildVisible();
    endResetModel();
}

void RestoreProposalListModel::setScope(domain::MetadataRestoreScope scope)
{
    if (scope.sourceKey == m_scope.sourceKey && scope.playlist == m_scope.playlist) {
        return;
    }
    beginResetModel();
    m_scope = std::move(scope);
    rebuildVisible();
    endResetModel();
}

bool RestoreProposalListModel::inScope(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_proposals.size())) {
        return false;
    }
    return domain::proposalInRestoreScope(m_proposals[static_cast<std::size_t>(index)], m_scope);
}

std::vector<int> RestoreProposalListModel::unstagedInScope() const
{
    std::vector<int> indices;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (m_stagedChanges[i].isEmpty() && domain::proposalInRestoreScope(m_proposals[i], m_scope)) {
            indices.push_back(static_cast<int>(i));
        }
    }
    return indices;
}

int RestoreProposalListModel::tickableInScope() const
{
    return static_cast<int>(std::count_if(m_proposals.begin(), m_proposals.end(), [this](const auto &proposal) {
        return proposal.tickable() && domain::proposalInRestoreScope(proposal, m_scope);
    }));
}

std::vector<int> RestoreProposalListModel::stagedOutsideScope() const
{
    std::vector<int> indices;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (!m_stagedChanges[i].isEmpty() && !domain::proposalInRestoreScope(m_proposals[i], m_scope)) {
            indices.push_back(static_cast<int>(i));
        }
    }
    return indices;
}

int RestoreProposalListModel::sourceIndexOfRow(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_visible.size())) {
        return -1;
    }
    return m_visible[static_cast<std::size_t>(row)];
}

int RestoreProposalListModel::rowOfSourceIndex(int sourceIndex) const
{
    // m_visible is in proposal order (rebuildVisible), so a search, not a
    // walk: staging a whole list asks this once per row.
    const auto found = std::lower_bound(m_visible.begin(), m_visible.end(), sourceIndex);
    if (found == m_visible.end() || *found != sourceIndex) {
        return -1;
    }
    return static_cast<int>(found - m_visible.begin());
}

void RestoreProposalListModel::setStagedChanges(int index, QStringList changeIds)
{
    if (index < 0 || index >= static_cast<int>(m_proposals.size())) {
        return;
    }
    QStringList &slot = m_stagedChanges[static_cast<std::size_t>(index)];
    m_stagedCount += (changeIds.isEmpty() ? 0 : 1) - (slot.isEmpty() ? 0 : 1);
    m_stagedChangeCount += static_cast<int>(changeIds.size()) - static_cast<int>(slot.size());
    slot = std::move(changeIds);
    // Nothing to repaint when the row is filtered out, but the state
    // still has to be kept: the search is a view of the list, not a
    // different list.
    const int row = rowOfSourceIndex(index);
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row),
                         {StagedRole, AnalysisStagedRole, TickableRole, ChangedSinceChosenRole, LeftBySelectAllRole,
                          GridOverCuesNoteRole, RestoreAnywayTextRole, GridOverCuesAnsweredRole});
    }
}

QStringList RestoreProposalListModel::stagedChanges(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_stagedChanges.size())) {
        return {};
    }
    return m_stagedChanges[static_cast<std::size_t>(index)];
}

void RestoreProposalListModel::recountCopies()
{
    m_copiesByStoredId.clear();
    for (const auto &proposal : m_proposals) {
        m_copiesByStoredId[proposal.storedId]++;
    }
}

void RestoreProposalListModel::removeAll(std::vector<int> indices)
{
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    indices.erase(std::remove_if(indices.begin(), indices.end(),
                                 [this](int index) { return index < 0 || index >= static_cast<int>(m_proposals.size()); }),
                  indices.end());
    if (indices.empty()) {
        return;
    }
    beginResetModel();
    // One pass, keeping what is not being removed, so a thousand removals
    // move each survivor once rather than once per removal before it.
    std::size_t next = 0;  // into indices
    std::size_t kept = 0;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (next < indices.size() && static_cast<std::size_t>(indices[next]) == i) {
            next++;
            const QStringList &gone = m_stagedChanges[i];
            m_stagedCount -= gone.isEmpty() ? 0 : 1;
            m_stagedChangeCount -= static_cast<int>(gone.size());
            continue;
        }
        if (kept != i) {
            m_proposals[kept] = std::move(m_proposals[i]);
            m_stagedChanges[kept] = std::move(m_stagedChanges[i]);
        }
        kept++;
    }
    m_proposals.resize(kept);
    m_stagedChanges.resize(kept);
    recountCopies();
    rebuildVisible();
    endResetModel();
}

bool RestoreProposalListModel::isStaged(int index) const
{
    return !stagedChanges(index).isEmpty();
}

QStringList RestoreProposalListModel::markKeysAt(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_proposals.size())) {
        return {};
    }
    // Its rows, with the library, as the ids of two libraries are the same
    // numbers; a track no library lists has its path alone.
    const domain::Track &track = m_proposals[static_cast<std::size_t>(index)].stickTrack;
    QStringList keys{QStringLiteral("file:") + QString::fromStdString(track.filePath)};
    for (const auto &row : track.catalogRows) {
        keys << QString::fromStdString(row.format + ":" + row.sourceId);
    }
    return keys;
}

bool RestoreProposalListModel::changedSinceChosen(int index) const
{
    return !m_changed.isEmpty() && !isStaged(index) && m_changed.hasAny(markKeysAt(index));
}

int RestoreProposalListModel::changedSinceChosenInScope() const
{
    int count = 0;
    for (int index = 0; !m_changed.isEmpty() && index < totalCount(); ++index) {
        count += inScope(index) && changedSinceChosen(index) ? 1 : 0;
    }
    return count;
}

void RestoreProposalListModel::markChangedSinceChosen(int index)
{
    m_changed.add(markKeysAt(index));
    repaintChangedSinceChosen();
}

void RestoreProposalListModel::forgetChangedSinceChosen(int index)
{
    if (!m_changed.isEmpty() && m_changed.forget(markKeysAt(index))) {
        repaintChangedSinceChosen();
    }
}

void RestoreProposalListModel::clearChangedSinceChosen()
{
    if (!m_changed.isEmpty()) {
        m_changed.clear();
        repaintChangedSinceChosen();
    }
}

void RestoreProposalListModel::repaintChangedSinceChosen()
{
    if (!m_visible.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visible.size()) - 1),
                         {ChangedSinceChosenRole, LeftBySelectAllRole});
    }
}

bool RestoreProposalListModel::isAnalysisChange(const QString &changeId)
{
    return changeId.startsWith(QLatin1String("metadata-restore:analysis:"));
}

bool RestoreProposalListModel::isMetadataStaged(int index) const
{
    const QStringList changes = stagedChanges(index);
    return !std::all_of(changes.begin(), changes.end(), isAnalysisChange);
}

bool RestoreProposalListModel::cuesGoWithGrid(int index) const
{
    return m_proposals[static_cast<std::size_t>(index)].cuesOffered && isMetadataStaged(index);
}

bool RestoreProposalListModel::isAnalysisStaged(int index) const
{
    const QStringList changes = stagedChanges(index);
    return std::any_of(changes.begin(), changes.end(), isAnalysisChange);
}

void RestoreProposalListModel::setAnalysisOffers(std::vector<MetadataRestoreProposal> offers)
{
    const auto keyOf = [](const MetadataRestoreProposal &proposal) {
        return std::make_pair(proposal.storedId, proposal.stickTrack.filePath);
    };
    std::map<std::pair<std::string, std::string>, std::size_t> offerOf;
    for (std::size_t i = 0; i < offers.size(); ++i) {
        // The comparison reads the stick again. Where it finds the files
        // gone that the list's read still saw, it offers the cues as for
        // any track without them, and they go back with the files (#574).
        offers[i].keepCuesOnlyWhereLost();
        offerOf.emplace(keyOf(offers[i]), i);
    }
    std::vector<bool> taken(offers.size(), false);
    std::vector<int> empty;
    beginResetModel();
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        const auto found = offerOf.find(keyOf(m_proposals[i]));
        MetadataRestoreProposal &proposal = m_proposals[i];
        proposal.analysis = {};
        proposal.dropCuesOfTheAnalysis();
        if (found != offerOf.end()) {
            const MetadataRestoreProposal &offer = offers[found->second];
            proposal.analysis = offer.analysis;
            proposal.cueFileGone = offer.cueFileGone;
            if (!offer.cuesOnlyTo.empty()) {
                // Also where the row offers cues already: to Engine, say,
                // which lost its own before rekordbox did.
                proposal.joinCuesOf(offer);
            }
            taken[found->second] = true;
        }
        if (!m_proposals[i].offersAnything() && !m_proposals[i].analysis.offered()) {
            empty.push_back(static_cast<int>(i));
        }
    }
    for (std::size_t i = 0; i < offers.size(); ++i) {
        if (!taken[i] && offers[i].analysis.offered()) {
            // Its analysis, and the cues lost with it: whatever else it
            // might offer was decided by the scan that filled the list.
            offers[i].ratingOffered = false;
            offers[i].commentOffered = false;
            offers[i].genreOffered = false;
            m_proposals.push_back(std::move(offers[i]));
            m_stagedChanges.emplace_back();
        }
    }
    recountCopies();
    rebuildVisible();
    endResetModel();
    removeAll(std::move(empty));
}

void RestoreProposalListModel::setPadAnswer(int index, MetadataRestoreProposal::PadAnswer answer)
{
    m_proposals[static_cast<std::size_t>(index)].answer = answer;
    const int row = rowOfSourceIndex(index);
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row));
    }
}

void RestoreProposalListModel::setGridOverCuesWithCues(int index, domain::RestoreAnalysisOffer::OverCues over,
                                                       int cuesOffBeat)
{
    auto &offer = m_proposals[static_cast<std::size_t>(index)].analysis;
    offer.gridOverCuesWithCues = over;
    offer.cuesOffBeatWithCues = over == domain::RestoreAnalysisOffer::OverCues::OffTheBeat ? cuesOffBeat : 0;
    const int row = rowOfSourceIndex(index);
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row));
    }
}

void RestoreProposalListModel::setGridOverCuesAnswered(int index, bool answered)
{
    // To the question the row asks now: with the cues where they are staged.
    m_proposals[static_cast<std::size_t>(index)].analysis.answerGridOverCues(answered, cuesGoWithGrid(index));
    const int row = rowOfSourceIndex(index);
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row));
    }
}

void RestoreProposalListModel::landed(int index, bool metadata, bool analysis)
{
    if (index < 0 || index >= static_cast<int>(m_proposals.size())) {
        return;
    }
    MetadataRestoreProposal &proposal = m_proposals[static_cast<std::size_t>(index)];
    if (metadata) {
        // Cues that still wait for an answer were not written.
        if (!proposal.padsOpen()) {
            if (proposal.cuesOffered) {
                proposal.stickTrack.cues = proposal.cuesShown();
            }
            proposal.cues.clear();
            proposal.cuesOnlyTo.clear();
            proposal.cuesOffered = proposal.cuesOfferedWithAnalysis = proposal.cuesConflict = proposal.cuesFillAGap = false;
            proposal.beforeJoin.reset();  // written: nothing to go back to
        }
        proposal.ratingOffered = proposal.commentOffered = proposal.genreOffered = false;
    }
    if (analysis) {
        for (const auto &row : proposal.stickTrack.catalogRows) {
            if (proposal.analysis.bringsCueFile(row.analysisFile)) {
                proposal.cueFileGone.erase(MetadataRestoreProposal::rowKey(row));
            }
        }
        proposal.analysis = {};
    }
    const int row = rowOfSourceIndex(index);
    if (row >= 0) {
        emit dataChanged(this->index(row), this->index(row));
    }
}

}  // namespace seabass::gui
