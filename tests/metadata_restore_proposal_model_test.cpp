// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The restore page's proposal list. Staging is kept per proposal, not per
// stored track: one stored track can match several tracks on the stick, and
// keyed by the stored id, Select All staged only the first of them while
// Select None cleared the second's entry and found nothing left for the
// first -- about every second row stayed ticked on a stick with duplicated
// files. Each row also says what a restore writes, where, and to how many.

#include <QCoreApplication>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "domain/metadata_restore.hpp"
#include "gui/metadata_restore_proposal_model.hpp"

using seabass::domain::MetadataRestoreProposal;
using seabass::gui::RestoreProposalListModel;

namespace
{

int nextRowId = 100;

MetadataRestoreProposal proposal(const std::string &storedId, const std::string &file,
                                 const std::vector<std::string> &formats)
{
    MetadataRestoreProposal p;
    p.storedId = storedId;
    p.stickTrack.title = file;
    p.stickTrack.filename = file;
    p.stickTrack.filePath = "/stick/Contents/" + file;
    for (const auto &format : formats) {
        seabass::domain::CatalogRowRef row;
        row.format = format;
        row.sourceId = std::to_string(nextRowId++);
        p.stickTrack.catalogRows.push_back(row);
    }
    return p;
}

bool stagedAtRow(const RestoreProposalListModel &model, int row)
{
    return model.data(model.index(row), RestoreProposalListModel::StagedRole).toBool();
}

QString summaryAtRow(const RestoreProposalListModel &model, int row)
{
    return model.data(model.index(row), RestoreProposalListModel::RestoreSummaryRole).toString();
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    // Two tracks on the stick matched to one stored track, and one more.
    MetadataRestoreProposal first = proposal("7", "Major Tom.mp3", {"rekordbox", "onelibrary"});
    first.cuesOffered = true;
    first.cuesConflict = true;
    first.cues.resize(3);
    for (int pad = 1; pad <= 3; ++pad) {
        first.cues[pad - 1].kind = seabass::domain::CuePoint::Kind::Hot;
        first.cues[pad - 1].hotCueNumber = pad;
        first.cues[pad - 1].positionMs = 60000.0;
    }
    first.cuesToleranceMs = 10.0;
    first.storedAt = 2000;
    first.stickModifiedAt = 1000;
    first.stickTrack.cues = {first.cues[0], first.cues[1]};
    for (auto &cue : first.stickTrack.cues) {
        cue.positionMs = 30000.0;  // in the first second they would stay
    }
    first.stickTrack.catalogRows[0].cues = first.stickTrack.catalogRows[1].cues = first.stickTrack.cues;
    first.ratingOffered = true;
    first.rating = 4;
    MetadataRestoreProposal copy = proposal("7", "Major Tom (copy).mp3", {"engine"});
    copy.commentOffered = true;
    copy.comment = "drop at 1:04";
    MetadataRestoreProposal other = proposal("9", "Other.mp3", {"rekordbox"});
    other.commentOffered = true;
    other.comment = "rekordbox alone cannot take this";

    // ---- case 1: two tracks matched to one stored track stage apart
    {
        RestoreProposalListModel model;
        model.setProposals({first, copy, other});
        model.setStagedChanges(0, {QStringLiteral("metadata-restore:rekordbox:100")});
        model.setStagedChanges(1, {QStringLiteral("metadata-restore:engine:102")});
        assert(model.isStaged(0) && model.isStaged(1) && model.stagedCount() == 2);
        assert(stagedAtRow(model, 0) && stagedAtRow(model, 1));

        // Unstaging one leaves the other exactly as it was -- the second
        // half of the every-second-row bug.
        model.setStagedChanges(1, {});
        assert(model.isStaged(0) && !model.isStaged(1) && model.stagedCount() == 1);
        assert(stagedAtRow(model, 0) && !stagedAtRow(model, 1));
        model.setStagedChanges(0, {});
        assert(model.stagedCount() == 0 && !stagedAtRow(model, 0));
        std::cout << "case 1 (two tracks matched to one stored track stage and unstage apart) OK\n";
    }

    // ---- case 2: removing rows keeps every other row's staging with its
    //      own proposal, and the counts with it
    {
        RestoreProposalListModel model;
        model.setProposals({first, copy, other});
        const QString firstChange = QStringLiteral("metadata-restore:rekordbox:100");
        const QString copyChange = QStringLiteral("metadata-restore:engine:102");
        const QString otherChange = QStringLiteral("metadata-restore:rekordbox:103");
        model.setStagedChanges(0, {firstChange});
        model.setStagedChanges(1, {copyChange});
        model.setStagedChanges(2, {otherChange});
        assert(model.stagedCount() == 3 && model.stagedChangeCount() == 3);
        // Out of order, repeated and out of range: taken once each, the
        // rest ignored.
        model.removeAll({2, 0, 2, -1, 7});
        assert(model.totalCount() == 1 && model.rowCount() == 1);
        assert(model.stagedChanges(0) == QStringList{copyChange} && "the survivor keeps its own staging");
        assert(model.stagedCount() == 1 && model.stagedChangeCount() == 1);
        model.removeAll({});
        assert(model.totalCount() == 1);
        std::cout << "case 2 (staging stays with its proposal when rows go) OK\n";
    }

    // ---- case 3: a search narrows the view, not the staging
    {
        RestoreProposalListModel model;
        model.setProposals({first, copy, other});
        model.setStagedChanges(2, {QStringLiteral("metadata-restore:rekordbox:103")});
        model.setFilter(QStringLiteral("other"));
        assert(model.rowCount() == 1 && stagedAtRow(model, 0));
        model.setFilter(QString());
        assert(model.rowCount() == 3 && stagedAtRow(model, 2) && !stagedAtRow(model, 0));
        std::cout << "case 3 (a search narrows the view, not the staging) OK\n";
    }

    // ---- case 4: each row says what a restore writes, where, and to how many
    {
        RestoreProposalListModel model;
        model.setProposals({first, copy, other});
        const QString firstSays = summaryAtRow(model, 0);
        assert(firstSays.startsWith(QStringLiteral("Restoring puts 3 cues and a 4-star rating from the backup on this track, "
                                                   "in DeviceLibrary and OneLibrary. Replaced on the stick: its 2 cues.")));
        assert(firstSays.contains(QStringLiteral("1 other track on this stick")));
        const QString copySays = summaryAtRow(model, 1);
        assert(copySays.startsWith(QStringLiteral("Restoring puts a comment from the backup on this track, in Engine")));
        assert(!copySays.contains(QStringLiteral("Replaced")));
        assert(copySays.contains(QStringLiteral("1 other track on this stick")));
        const QString otherSays = summaryAtRow(model, 2);
        assert(!otherSays.contains(QStringLiteral("other track")));
        assert(otherSays.contains(QStringLiteral("comment stays behind")));
        // A comment for DeviceLibrary and OneLibrary says it reaches only OneLibrary;
        // zero stars is spoken as such; a track no catalog lists offers nothing.
        MetadataRestoreProposal both = proposal("11", "Both.mp3", {"rekordbox", "onelibrary"});
        both.commentOffered = true;
        both.comment = "for OneLibrary only";
        both.ratingOffered = true;
        both.rating = 0;
        MetadataRestoreProposal nowhere = proposal("12", "Streaming.mp3", {});
        nowhere.ratingOffered = true;
        nowhere.rating = 3;
        RestoreProposalListModel more;
        more.setProposals({both, nowhere});
        const QString bothSays = summaryAtRow(more, 0);
        assert(bothSays.startsWith(QStringLiteral("Restoring puts a zero-star rating and a comment from the backup on this track")));
        assert(bothSays.contains(QStringLiteral("comment goes only to OneLibrary")));
        assert(summaryAtRow(more, 1).startsWith(QStringLiteral("Nothing can be restored")));
        // And once a copy has landed and gone, the other no longer claims one.
        model.removeAll({1});
        assert(!summaryAtRow(model, 0).contains(QStringLiteral("other track")));
        std::cout << "case 4 (each row says what a restore writes, where, and to how many) OK\n";
    }

    // ---- case 4b (#463): what goes from the stick, on the row and in words
    {
        const auto at = [](const RestoreProposalListModel &model, int row, int role) { return model.data(model.index(row), role); };
        MetadataRestoreProposal all = first;
        all.commentOffered = all.commentConflict = all.ratingConflict = true;
        all.comment = "peak time";
        all.stickTrack.comment = "100%1 mine";
        all.stickTrack.rating = 1;
        for (auto &row : all.stickTrack.catalogRows) {
            row.annotation = {1, "100%1 mine"};
        }
        MetadataRestoreProposal rating = proposal("13", "Rated.mp3", {"rekordbox"});
        rating.ratingOffered = rating.ratingConflict = true;
        rating.rating = 4;
        rating.stickTrack.rating = rating.stickTrack.catalogRows[0].annotation.rating = 2;
        MetadataRestoreProposal unread = proposal("14", "Unread.mp3", {"rekordbox"});
        unread.cuesOffered = true;
        unread.cues = first.cues;
        unread.stickTrack.catalogRows[0].cuesDamaged = true;
        unread.cuesOnlyTo.insert(MetadataRestoreProposal::rowKey(unread.stickTrack.catalogRows[0]));
        // Libraries that differ, and OneLibrary's name for a cue.
        MetadataRestoreProposal differ = proposal("15", "Differ.mp3", {"rekordbox", "onelibrary", "engine"});
        differ.ratingOffered = differ.commentOffered = true;
        differ.rating = 5;
        differ.comment = "peak time";
        auto &differRows = differ.stickTrack.catalogRows;
        differRows[0].annotation = {3, "DeviceLibrary's"};
        differRows[1].annotation = {3, "warm"};
        differRows[2].annotation = {2, "late"};
        MetadataRestoreProposal named = proposal("16", "Named.mp3", {"rekordbox", "onelibrary"});
        named.cuesOffered = named.cuesConflict = true;
        named.cues = {first.cues[0], first.cues[1]};
        named.cues[1].positionMs = 90000.0;
        named.cuesToleranceMs = 10.0;
        named.storedAt = 2000;
        named.stickModifiedAt = 1000;
        named.stickTrack.cues = {named.cues[0]};
        for (auto &row : named.stickTrack.catalogRows) {
            row.cues = {named.cues[0]};
            row.cues[0].comment = row.format == "rekordbox" ? "Drop" : "Break";
        }

        RestoreProposalListModel model;
        model.setProposals({all, rating, copy, unread, differ, named});
        assert(summaryAtRow(model, 0).startsWith(
            QStringLiteral("Restoring puts 3 cues, a 4-star rating and a comment from the backup on this track, in DeviceLibrary "
                           "and OneLibrary. Replaced on the stick: its 2 cues, its 1 star and its comment “100%1 mine”.")));
        assert(at(model, 0, RestoreProposalListModel::ReplacesTextRole).toString()
               == QStringLiteral("replaces 2 cues, 1 star and the comment"));
        assert(at(model, 0, RestoreProposalListModel::LeftBySelectAllRole).toBool());
        assert(summaryAtRow(model, 1)
               == QStringLiteral("Restoring puts a 4-star rating from the backup on this track, in DeviceLibrary. "
                                 "Replaced on the stick: its 2 stars."));
        assert(at(model, 1, RestoreProposalListModel::ReplacesNoteRole).toString()
               == QStringLiteral("Restoring replaces what the stick has: its 2 stars. Select All leaves this track for you to tick."));
        assert(at(model, 2, RestoreProposalListModel::ReplacesTextRole).toString().isEmpty());
        assert(at(model, 2, RestoreProposalListModel::ReplacesNoteRole).toString().isEmpty());
        assert(!at(model, 2, RestoreProposalListModel::LeftBySelectAllRole).toBool());
        assert(at(model, 3, RestoreProposalListModel::ReplacesTextRole).toString().isEmpty());
        assert(at(model, 3, RestoreProposalListModel::LeftBySelectAllRole).toBool() && "left for its unread list");
        assert(at(model, 4, RestoreProposalListModel::ReplacesTextRole).toString()
               == QStringLiteral("replaces ratings of 2 and 3 stars and the comments"));
        assert(at(model, 4, RestoreProposalListModel::ReplacesNoteRole).toString()
               == QStringLiteral("Restoring replaces what the stick has: its ratings of 2 and 3 stars and its comments “warm” "
                                 "and “late”. Select All leaves this track for you to tick."));
        assert(at(model, 5, RestoreProposalListModel::ReplacesTextRole).toString() == QStringLiteral("replaces 1 cue name"));
        assert(at(model, 5, RestoreProposalListModel::ReplacesNoteRole).toString()
               == QStringLiteral("Restoring replaces what the stick has: the name of 1 cue. Select All leaves this track for you "
                                 "to tick."));
        assert(at(model, 5, RestoreProposalListModel::LeftBySelectAllRole).toBool());
        std::cout << "case 4b (a row says what of the stick goes, and whether Select All leaves it) OK\n";
    }

    // ---- case 5: the scope bounds what Select All stages, not only the view
    //
    // The stick and playlist pickers say what a restore is for, so what
    // they leave out is neither shown nor staged by Select All, and a
    // staged row they leave out is handed back to be unstaged. The search
    // narrows the view within the scope and nothing more.
    {
        MetadataRestoreProposal fromA1 = proposal("20", "A1.mp3", {"rekordbox"});
        fromA1.storedFromLibraryId = "stick-a";
        fromA1.storedPlaylists = {"Warm Up"};
        MetadataRestoreProposal fromA2 = proposal("21", "A2.mp3", {"engine"});
        fromA2.storedFromLibraryId = "stick-a";
        fromA2.stickTrack.playlists = {seabass::domain::PlaylistMembership{"Closing", 1}};
        MetadataRestoreProposal fromB = proposal("22", "B1.mp3", {"rekordbox"});
        fromB.storedFromLibraryId = "stick-b";
        fromB.storedPlaylists = {"Warm Up"};
        for (auto *p : {&fromA1, &fromA2, &fromB}) {
            p->cuesOffered = true;
            p->cues.resize(2);
        }

        RestoreProposalListModel model;
        model.setProposals({fromA1, fromA2, fromB});
        model.setStagedChanges(2, {QStringLiteral("metadata-restore:rekordbox:b")});
        assert(model.scopedCount() == 3 && model.unstagedInScope() == (std::vector<int>{0, 1}));

        model.setScope({"id:stick-a", {}});
        assert(model.rowCount() == 2 && model.scopedCount() == 2);
        assert(model.unstagedInScope() == (std::vector<int>{0, 1}) && "Select All stages stick A's two");
        assert(model.stagedOutsideScope() == (std::vector<int>{2}) && "and B's staged row has to come off");
        assert(!model.inScope(2));

        // One playlist inside that stick. "Warm Up" is on A1 by the
        // backup's record; A2 is only in "Closing", on the stick's own.
        model.setScope({"id:stick-a", "Warm Up"});
        assert(model.rowCount() == 1 && model.scopedCount() == 1);
        assert(model.unstagedInScope() == (std::vector<int>{0}));
        model.setScope({"id:stick-a", "Closing"});
        assert(model.unstagedInScope() == (std::vector<int>{1}) && "the stick's playlists count too");

        // The search narrows the view inside the scope, never the scope:
        // Select All still stages what the search hides.
        model.setScope({{}, "Warm Up"});
        model.setFilter(QStringLiteral("B1"));
        assert(model.rowCount() == 1 && model.scopedCount() == 2);
        assert(model.unstagedInScope() == (std::vector<int>{0}) && "A1 is in scope although the search hides it");
        assert(model.stagedOutsideScope().empty() && "B1 is staged and in scope");
        assert(model.data(model.index(0), RestoreProposalListModel::TitleRole).toString() == QStringLiteral("B1.mp3"));
        std::cout << "case 5 (the scope bounds what Select All stages, the search only what is shown) OK\n";
    }

    // ---- case 6: a row hands the waveform what it needs, and only that
    {
        MetadataRestoreProposal offered = proposal("30", "Offered.mp3", {"rekordbox"});
        offered.stickTrack.durationSeconds = 200.0;
        offered.cuesOffered = true;
        seabass::domain::CuePoint hot;
        hot.kind = seabass::domain::CuePoint::Kind::Hot;
        hot.hotCueNumber = 3;
        hot.positionMs = 64'000.0;
        offered.cues = {hot};
        offered.stickTrack.cues = {};
        offered.storedPlaylists = {"Warm Up"};
        offered.stickTrack.playlists = {seabass::domain::PlaylistMembership{"Closing", 2}};
        MetadataRestoreProposal notOffered = proposal("31", "Kept.mp3", {"rekordbox"});
        notOffered.ratingOffered = true;
        notOffered.rating = 3;
        seabass::domain::CuePoint memory;
        memory.positionMs = 1'000.0;
        notOffered.stickTrack.cues = {memory, memory};

        RestoreProposalListModel model;
        model.setProposals({offered, notOffered});
        const QVariantList cues = model.data(model.index(0), RestoreProposalListModel::CuesRole).toList();
        assert(cues.size() == 1 && "the cues the restore would write");
        assert(cues[0].toMap()[QStringLiteral("positionMs")].toDouble() == 64'000.0);
        assert(cues[0].toMap()[QStringLiteral("kind")].toString() == QStringLiteral("hot"));
        assert(cues[0].toMap()[QStringLiteral("hotCueNumber")].toInt() == 3);
        // The same map every metadata list hands out, the store's own
        // browse list included, and that one always carried the position
        // as text too.
        assert(cues[0].toMap()[QStringLiteral("positionText")].toString() == QStringLiteral("1:04"));
        assert(model.data(model.index(0), RestoreProposalListModel::DurationMsRole).toDouble() == 200'000.0);
        assert(model.data(model.index(1), RestoreProposalListModel::CuesRole).toList().size() == 2
               && "cues not on offer: the track keeps its own, so those are what it shows");
        assert(model.data(model.index(0), RestoreProposalListModel::PlaylistNamesRole).toString()
               == QStringLiteral("Warm Up, Closing"));
        std::cout << "case 6 (a row hands the waveform the cues the restore would leave) OK\n";
    }

    // ---- case 7: beat grids and waveforms (#149) are a half of their own
    {
        using Offer = seabass::domain::RestoreAnalysisOffer;
        MetadataRestoreProposal forFirst = first;
        forFirst.analysis.kind = Offer::Kind::Replaces;
        MetadataRestoreProposal alone = proposal("40", "Alone.mp3", {"rekordbox"});
        alone.ratingOffered = true;  // not the scan's to offer: dropped
        alone.analysis.kind = Offer::Kind::FillsAGap;
        alone.analysis.seabassGrid = true;
        MetadataRestoreProposal refused = proposal("41", "Refused.mp3", {"rekordbox"});
        refused.analysis.kind = Offer::Kind::Refused;
        refused.analysis.refusal = "why";

        RestoreProposalListModel model;
        model.setProposals({first, other});
        const QString cues = QStringLiteral("metadata-restore:rekordbox:100");
        const QString grid = QStringLiteral("metadata-restore:analysis:/contents/a.mp3");
        model.setStagedChanges(0, {cues});
        model.setAnalysisOffers({alone, forFirst, refused});
        assert(model.totalCount() == 3 && "the one with only an analysis is added, the refused one is not");
        assert(model.isMetadataStaged(0) && !model.isAnalysisStaged(0) && "the ticks stay");
        const auto at = [&](int row, int role) { return model.data(model.index(row), role); };
        assert(at(0, RestoreProposalListModel::AnalysisOfferRole).toString() == QStringLiteral("replaces"));
        assert(at(1, RestoreProposalListModel::AnalysisOfferRole).toString().isEmpty());
        assert(at(2, RestoreProposalListModel::AnalysisOfferRole).toString() == QStringLiteral("gap"));
        assert(!at(2, RestoreProposalListModel::OffersMetadataRole).toBool());
        assert(at(2, RestoreProposalListModel::SeabassGridRole).toBool());
        assert(summaryAtRow(model, 2).contains(QStringLiteral("beat grid, made by Seabass")));

        // The row's tick is the cues', or the analysis's where it is alone.
        model.setStagedChanges(0, {grid});
        assert(!stagedAtRow(model, 0) && model.isAnalysisStaged(0) && model.isStaged(0));
        model.setStagedChanges(2, {grid});
        assert(stagedAtRow(model, 2));

        // One half landed: the other is still on offer.
        model.setStagedChanges(0, {});
        model.landed(0, true, false);
        assert(!model.proposals()[0].offersAnything() && model.proposals()[0].analysis.offered());
        model.setStagedChanges(2, {});
        model.setAnalysisOffers({});
        assert(model.totalCount() == 1 && "without the choice, rows with nothing else are gone");
        assert(model.proposals()[0].storedId == "9");
        std::cout << "case 7 (beat grids and waveforms are a half of their own) OK\n";
    }

    std::cout << "metadata_restore_proposal_model_test: all cases passed\n";
    // The places of a pad in question: a loop is called one, and times
    // that look equal get as many decimals as they need.
    {
        const auto note = [](double backupMs, double engineMs, bool loop, bool known = false, bool rekordboxHasIt = false) {
            seabass::domain::MetadataRestoreProposal proposal;
            proposal.cuesOffered = true;
            proposal.cuesToleranceMs = 10.0;
            seabass::domain::CuePoint cue;
            cue.kind = seabass::domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 3;
            cue.positionMs = backupMs;
            proposal.cues = {cue};
            if (known) {
                proposal.engineCues = {cue};  // so the other is rekordbox's
            }
            const seabass::domain::CuePoint rekordbox = cue;
            cue.positionMs = engineMs;
            cue.isLoop = loop;
            cue.loopEndMs = loop ? engineMs + 4000.0 : 0.0;
            proposal.stickTrack.catalogRows = {{"engine", "1"}};
            proposal.stickTrack.catalogRows[0].cues = {cue};
            if (rekordboxHasIt) {
                proposal.stickTrack.catalogRows.push_back({"rekordbox", "2"});
                proposal.stickTrack.catalogRows[1].cues = {rekordbox};
            }
            RestoreProposalListModel model;
            model.setProposals({proposal});
            const int role = model.roleNames().key("padsNote");
            const QString text = model.data(model.index(0, 0), role).toString();
            std::cout << "  " << text.toStdString() << std::endl;
            return text;
        };
        assert(note(10600.0, 70000.0, false) == "Pad 3: 0:11 in the backup, 1:10 in Engine.");
        assert(note(10600.0, 70000.0, true) == "Pad 3: 0:11 in the backup, loop at 1:10 in Engine.");
        assert(note(10600.0, 10800.0, false) == "Pad 3: 0:10.6 in the backup, 0:10.8 in Engine.");
        assert(note(10600.0, 70000.0, false, true) == "Pad 3: 0:11 in the backup of rekordbox, 1:10 in Engine.");
        assert(note(10600.0, 70000.0, false, true, true) == "Pad 3: 0:11 in rekordbox, 1:10 in Engine.");
        assert(note(59980.0, 60010.0, false) == "Pad 3: 0:59.98 in the backup, 1:00.01 in Engine.");
    }

    // ---- case 8 (#289): a pad Engine keeps empty because rekordbox has
    //      another cue there says so on the row
    {
        const auto hot = [](int pad, double ms) {
            seabass::domain::CuePoint cue;
            cue.kind = seabass::domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = ms;
            return cue;
        };
        const auto padsNoteOf = [](const MetadataRestoreProposal &p) {
            RestoreProposalListModel model;
            model.setProposals({p});
            const int role = model.roleNames().key("padsNote");
            return model.data(model.index(0, 0), role).toString();
        };

        // Case 13 of the ticket: rekordbox and OneLibrary differ from each
        // other, rekordbox has another cue on pad 3, Engine's pad 3 is
        // empty, and the backup has a cue there: it stays out of Engine.
        MetadataRestoreProposal case13 = proposal("50", "Case13.mp3", {"rekordbox", "onelibrary", "engine"});
        case13.cuesOffered = true;
        case13.cuesToleranceMs = 10.0;
        case13.storedAt = 2000;
        case13.stickModifiedAt = 1000;
        case13.cues = {hot(3, 10'000.0)};
        case13.stickTrack.catalogRows[0].cues = {hot(3, 70'000.0), hot(5, 20'000.0)};
        case13.stickTrack.catalogRows[1].cues = {hot(3, 65'000.0)};
        case13.stickTrack.catalogRows[2].cues = {};
        const auto engineGets = case13.cuesFor("engine");
        assert(std::none_of(engineGets.begin(), engineGets.end(), [](const seabass::domain::CuePoint &cue) {
            return cue.kind == seabass::domain::CuePoint::Kind::Hot && cue.hotCueNumber == 3;
        }) && "the backup's pad 3 cue really stays out of Engine");
        const QString note13 = padsNoteOf(case13);
        std::cout << "  " << note13.toStdString() << std::endl;
        assert(note13 == QStringLiteral("Pad 3 stays empty in Engine: rekordbox has another cue there."));

        // Without the case: Engine has its own cue on the pad, or rekordbox
        // has the backup's one there, or no cues are offered: no such note.
        MetadataRestoreProposal engineHas = case13;
        engineHas.stickTrack.catalogRows[2].cues = {hot(3, 30'000.0)};
        assert(!padsNoteOf(engineHas).contains(QStringLiteral("stays empty")));

        MetadataRestoreProposal sameCue = case13;
        sameCue.stickTrack.catalogRows[0].cues = {hot(3, 10'000.0), hot(5, 20'000.0)};
        assert(!padsNoteOf(sameCue).contains(QStringLiteral("stays empty")));

        // Review follow-up: the backup's pad 3 is a loop, Engine already holds
        // the cue rekordbox has there: the pad is not empty, so no note.
        MetadataRestoreProposal loopBesideCue = case13;
        // Backup older than the stick: keeps rekordboxTakesCues() false once the two libraries agree.
        loopBesideCue.storedAt = 1000;
        loopBesideCue.stickModifiedAt = 2000;
        loopBesideCue.cues = {hot(3, 10'000.0)};
        loopBesideCue.cues[0].isLoop = true;
        loopBesideCue.cues[0].loopEndMs = 12'000.0;
        loopBesideCue.stickTrack.catalogRows[1].cues = {hot(3, 70'000.0), hot(5, 20'000.0)};
        loopBesideCue.stickTrack.catalogRows[2].cues = {hot(3, 70'000.0)};
        assert(!padsNoteOf(loopBesideCue).contains(QStringLiteral("stays empty")));

        // A backup with a cue and a loop on one pad gives one sentence.
        MetadataRestoreProposal cueAndLoop = case13;
        // Backup older than the stick: keeps rekordboxTakesCues() false once the two libraries agree.
        cueAndLoop.storedAt = 1000;
        cueAndLoop.stickModifiedAt = 2000;
        auto loop3 = hot(3, 40'000.0);
        loop3.isLoop = true;
        loop3.loopEndMs = 42'000.0;
        cueAndLoop.cues = {hot(3, 10'000.0), loop3};
        cueAndLoop.stickTrack.catalogRows[1].cues = {hot(3, 70'000.0), hot(5, 20'000.0)};
        assert(padsNoteOf(cueAndLoop) == QStringLiteral("Pad 3 stays empty in Engine: rekordbox has another cue there."));
        assert(cueAndLoop.cuesKeptOutOfEngine().size() == 1);

        MetadataRestoreProposal notOffered = case13;
        notOffered.cuesOffered = false;
        assert(padsNoteOf(notOffered).isEmpty());
        std::cout << "case 8 (a pad Engine keeps empty says so on the row) OK\n";
    }

    // ---- case 9 (#425): a track the last save left alone, changed on the
    //      stick since it was chosen, keeps its mark when the stick is read
    //      again, wherever it is in the list, until it is staged again
    {
        const auto markedAtRow = [](const RestoreProposalListModel &model, int row) {
            return model.data(model.index(row), RestoreProposalListModel::ChangedSinceChosenRole).toBool();
        };
        RestoreProposalListModel model;
        model.setProposals({first, copy, other});
        assert(model.changedSinceChosenInScope() == 0);
        model.markChangedSinceChosen(1);
        assert(model.changedSinceChosen(1) && !model.changedSinceChosen(0) && !model.changedSinceChosen(2)
               && "the other track of the same stored one is not marked");
        model.setProposals({copy, other, first});
        assert(model.changedSinceChosen(0) && !model.changedSinceChosen(1) && !model.changedSinceChosen(2));
        assert(markedAtRow(model, 0) && !markedAtRow(model, 1) && model.changedSinceChosenInScope() == 1);
        // Staged it says so, and no longer that it changed.
        model.setStagedChanges(0, {QStringLiteral("metadata-restore:engine:102")});
        assert(!model.changedSinceChosen(0) && !markedAtRow(model, 0));
        model.setStagedChanges(0, {});
        assert(model.changedSinceChosen(0));
        model.forgetChangedSinceChosen(0);
        assert(!model.changedSinceChosen(0) && model.changedSinceChosenInScope() == 0);
        model.markChangedSinceChosen(2);
        model.clearChangedSinceChosen();
        assert(!model.changedSinceChosen(2));
        std::cout << "case 9 (a track changed since it was chosen keeps its mark when read again) OK\n";
    }

    // ---- case 10: a genre goes into Engine DJ alone, and is said so (#368)
    {
        MetadataRestoreProposal genre = proposal("11", "Genre.mp3", {"rekordbox", "engine"});
        genre.genreOffered = true;
        genre.genre = "Deep House";
        MetadataRestoreProposal engineOnly = proposal("12", "Engine.mp3", {"engine"});
        engineOnly.genreOffered = true;
        engineOnly.genre = "Techno";
        MetadataRestoreProposal toSync = proposal("13", "Sync.mp3", {"rekordbox", "engine"});
        toSync.ratingOffered = true;
        toSync.rating = 3;
        toSync.genreToSync = true;
        RestoreProposalListModel model;
        model.setProposals({genre, engineOnly, toSync});
        const QString genreSays = summaryAtRow(model, 0);
        assert(genreSays == QStringLiteral("Restoring puts the genre “Deep House” from the backup on this track, in Engine DJ.")
               && "a genre alone touches Engine DJ alone");
        assert(summaryAtRow(model, 1) == QStringLiteral("Restoring puts the genre “Techno” from the backup on this track, in Engine DJ."));
        genre.ratingOffered = true;
        genre.rating = 2;
        model.setProposals({genre});
        assert(summaryAtRow(model, 0)
               == QStringLiteral("Restoring puts a 2-star rating and the genre “Deep House” from the backup on this track, "
                                 "in DeviceLibrary and Engine DJ. The genre goes only to Engine DJ."));
        model.setProposals({toSync});
        assert(summaryAtRow(model, 0).endsWith(
            QStringLiteral(" The genre in the backup stays out of Engine DJ, as rekordbox has another: Sync after rekordbox "
                           "Export can bring rekordbox's genre.")));
        // Restored, it offers it no more.
        model.setProposals({engineOnly});
        model.landed(0, true, false);
        assert(!model.proposals()[0].genreOffered);
        std::cout << "case 10 (a genre goes into Engine DJ alone, and is said so) OK\n";
    }

    // rekordbox's files as the comparison finds them: gone, with one to put
    // back. The offer is made for every library, as the planner makes it.
    using Cues = std::vector<seabass::domain::CuePoint>;
    const auto hot = [](int pad, double positionMs) {
        seabass::domain::CuePoint cue;
        cue.kind = seabass::domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = pad;
        cue.positionMs = positionMs;
        return cue;
    };
    const Cues backedUp{hot(1, 30000.0), hot(2, 60000.0)};
    const auto rekordboxLost = [&](MetadataRestoreProposal later) {
        using Offer = seabass::domain::RestoreAnalysisOffer;
        auto &row = later.stickTrack.catalogRows[0];
        row.cues.clear();
        later.stickTrack.cues = later.stickTrack.catalogRows[1].cues;
        later.cuesOffered = true;
        later.cuesConflict = !later.stickTrack.cues.empty();
        later.cuesFillAGap = later.stickTrack.cues.empty();
        later.cues = backedUp;
        later.cuesOnlyTo.clear();
        later.cueFileGone = {MetadataRestoreProposal::rowKey(row)};
        later.analysis.kind = Offer::Kind::FillsAGap;
        Offer::Part part;
        part.library = "rekordbox";
        part.analyzePath = row.analysisFile;
        part.cueFile = true;
        later.analysis.parts = {part};
        return later;
    };
    const auto withFiles = [&](const char *file, const Cues &rekordbox, const Cues &engine) {
        MetadataRestoreProposal p = proposal("20", file, {"rekordbox", "engine"});
        p.stickTrack.catalogRows[0].analysisFile = "/PIONEER/USBANLZ/P001/0000/ANLZ0000.DAT";
        p.stickTrack.catalogRows[0].cues = rekordbox;
        p.stickTrack.catalogRows[1].cues = engine;
        p.stickTrack.cues = rekordbox.empty() ? engine : rekordbox;
        p.cuesToleranceMs = 10.0;
        return p;
    };

    // ---- case 11 (#574): a row that offers cues already gets those the
    // comparison finds lost as well, and is as before without the choice
    {
        for (const bool engineAlone : {true, false}) {
            // Offered to Engine by name, or to every library where
            // rekordbox has them all and so keeps its own.
            MetadataRestoreProposal listed = withFiles("Lost.mp3", backedUp, engineAlone ? Cues{} : Cues{backedUp[0]});
            listed.cuesOffered = true;
            listed.cues = backedUp;
            if (engineAlone) {
                listed.cuesOnlyTo = {MetadataRestoreProposal::rowKey(listed.stickTrack.catalogRows[1])};
            }
            const auto only = listed.cuesOnlyTo;
            assert(!listed.takesCues(listed.stickTrack.catalogRows[0]) && listed.takesCues(listed.stickTrack.catalogRows[1]));
            RestoreProposalListModel model;
            model.setProposals({listed});
            // Compared twice, as with another stick picked: nothing piles up.
            for (int times = 0; times < 2; ++times) {
                model.setAnalysisOffers({rekordboxLost(listed)});
                assert(model.totalCount() == 1);
                const MetadataRestoreProposal &now = model.proposals()[0];
                const auto &rows = now.stickTrack.catalogRows;
                assert(now.cuesGoTo(rows[0], true) && "rekordbox gets the cues it lost with its files");
                assert(!now.cuesGoTo(rows[0], false) && "with the files only");
                assert(now.cuesGoTo(rows[1], false) && "and Engine the ones the list offered it");
                assert(now.cuesOnlyTo.size() == (engineAlone ? 2u : 0u));
            }
            model.setAnalysisOffers({});
            assert(model.totalCount() == 1);
            const MetadataRestoreProposal &after = model.proposals()[0];
            assert(after.cuesOffered && after.cues.size() == 2 && after.cuesOnlyTo == only && "the list's own offer stays");
            assert(after.stickTrack.catalogRows[0].cues.size() == 2);
        }

        // One not listed, with an offer for named rows: those, and the ones
        // that lost their files.
        MetadataRestoreProposal named = rekordboxLost(withFiles("Named.mp3", {}, {}));
        named.cuesOnlyTo = {MetadataRestoreProposal::rowKey(named.stickTrack.catalogRows[1])};
        RestoreProposalListModel model;
        model.setProposals({});
        model.setAnalysisOffers({named});
        assert(model.totalCount() == 1);
        assert(model.proposals()[0].cuesGoTo(named.stickTrack.catalogRows[0], true));
        assert(model.proposals()[0].cuesGoTo(named.stickTrack.catalogRows[1], false));
        std::cout << "case 11 (cues found lost join the ones a row offers already) OK\n";
    }

    // ---- case 12 (#574): cues that went with the files are neither replaced
    // nor other ones than the backup's
    {
        MetadataRestoreProposal listed = withFiles("Rated.mp3", {hot(1, 90000.0), hot(3, 120000.0)}, {backedUp[1]});
        listed.ratingOffered = true;
        listed.rating = 4;
        listed.cuesConflict = true;
        MetadataRestoreProposal later = rekordboxLost(listed);
        later.ratingOffered = false;
        // A rating set since: the save compares with the one the list saw.
        later.stickTrack.catalogRows[0].annotation.rating = 2;
        RestoreProposalListModel model;
        model.setProposals({listed});
        model.setAnalysisOffers({later});
        const MetadataRestoreProposal &now = model.proposals()[0];
        assert(now.cuesGoTo(now.stickTrack.catalogRows[0], true));
        assert(!now.cuesConflict && now.replaced(true).cues == 0);
        assert(!now.replaced(true).conflict && "Select All takes it");
        assert(!now.stickTrack.catalogRows[0].annotation.rating);
        model.setAnalysisOffers({});
        const MetadataRestoreProposal &after = model.proposals()[0];
        assert(after.ratingOffered && !after.cuesOffered && after.cuesConflict && after.cues.empty());
        assert(after.stickTrack.catalogRows[0].cues.size() == 2);
        std::cout << "case 12 (cues that went with the files are not replaced) OK\n";
    }

    // ---- case 13 (#661): a library on the stick could not be read -------
    {
        const auto textAt = [](const RestoreProposalListModel &model, int role) {
            return model.data(model.index(0), role).toString();
        };
        for (const bool replaces : {false, true}) {
            MetadataRestoreProposal p = proposal("21", "Unread.mp3", {"rekordbox"});
            p.ratingOffered = true;
            p.rating = 3;
            if (replaces) {
                p.stickTrack.rating = 1;
                p.stickTrack.catalogRows[0].annotation.rating = 1;
                p.ratingUnsure = true;
            }
            for (const bool unread : {false, true}) {
                p.leaveOutUnread(unread ? std::vector<std::string>{"engine"} : std::vector<std::string>{});
                RestoreProposalListModel model;
                model.setProposals({p});
                assert(model.data(model.index(0), RestoreProposalListModel::LeftBySelectAllRole).toBool() == (unread || replaces));
                const QString badge = textAt(model, RestoreProposalListModel::ReplacesTextRole);
                const QString note = textAt(model, RestoreProposalListModel::ReplacesNoteRole);
                assert(badge.contains("can't be compared") == unread);
                assert(badge.contains("replaces 1 star") == replaces);
                assert(note.contains("couldn't read Engine DJ") == unread);
                assert(note.contains("tick this track to restore it anyway") == unread && "what next");
                assert(note.contains("Seabass can't tell which is newer") == (replaces && !unread) && "one reason, not two");
                assert(note.contains("its 1 star") == replaces && "what goes is said all the same");
                assert(summaryAtRow(model, 0).contains("couldn't read Engine DJ") == unread);
            }
        }
        assert(seabass::gui::unreadLibraryNames({"engine", "onelibrary", "rekordbox"})
               == QStringLiteral("DeviceLibrary, OneLibrary and Engine DJ"));

        // The comparison reads the stick again: a library it could not read
        // counts for the cues it adds, and no longer without them.
        MetadataRestoreProposal listed = withFiles("Later.mp3", backedUp, Cues{});
        listed.cuesOffered = true;
        listed.cues = backedUp;
        listed.cuesOnlyTo = {MetadataRestoreProposal::rowKey(listed.stickTrack.catalogRows[1])};
        MetadataRestoreProposal later = rekordboxLost(listed);
        later.leaveOutUnread({"onelibrary"});
        RestoreProposalListModel model;
        model.setProposals({listed});
        model.setAnalysisOffers({later});
        assert(model.proposals()[0].cannotCompare());
        model.setAnalysisOffers({});
        assert(model.proposals()[0].cuesOffered && !model.proposals()[0].cannotCompare());
        std::cout << "case 13 (a track that cannot be compared says why, and what next) OK\n";
    }

    return 0;
}
