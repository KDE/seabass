// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <iostream>

#include <QGuiApplication>

#include "gui/metadata_backup_proposal_model.hpp"

using seabass::domain::MetadataBackupProposal;
using seabass::gui::BackupProposalListModel;

namespace
{
MetadataBackupProposal proposal(const std::string &title, std::vector<std::string> playlists)
{
    MetadataBackupProposal p;
    p.stickTrack.title = title;
    p.stickTrack.sourceId = title;
    for (auto &name : playlists) {
        p.stickTrack.playlists.push_back({name, 1});
    }
    p.isNew = true;
    return p;
}
}  // namespace

// Select All in Metadata Backup stays inside the picked playlist, as the
// Restore page's does: it staged the whole stick while the list showed
// one playlist. The search does not narrow it, and nothing already
// staged outside the playlist is dropped, though a Save is of the picked
// playlist only: what is staged outside it is neither counted nor saved.
int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    BackupProposalListModel model;
    model.setProposals({proposal("Aria", {"Warmup"}), proposal("Bloom", {"Warmup", "Peak"}),
                        proposal("Closer", {"Peak"})});

    model.setFilter(QString(), QStringLiteral("Warmup"));
    assert(model.rowCount() == 2);
    model.stageAll();
    assert(model.stagedCount() == 2 && "the playlist's two, not the stick's three");
    assert(model.isStaged(0) && model.isStaged(1) && !model.isStaged(2));
    std::cout << "case (Select All stays inside the picked playlist) OK\n";

    model.unstageAll();
    model.setFilter(QStringLiteral("Aria"), QStringLiteral("Warmup"));
    assert(model.rowCount() == 1);
    model.stageAll();
    assert(model.stagedCount() == 2 && "a search does not narrow it: Bloom too");
    std::cout << "case (the search does not narrow Select All) OK\n";

    model.unstageAll();
    model.setStaged(2, true);
    model.setFilter(QString(), QStringLiteral("Warmup"));
    model.stageAll();
    assert(model.isStaged(2) && "what was staged outside stays");
    assert(model.stagedCount() == 2 && model.scopedCount() == 2 && "but a playlist's Save counts its own tracks");
    assert(model.stagedTracks().size() == 2 && model.stagedDescriptions().size() == 2);
    model.setFilter(QString(), QString());
    assert(model.stagedCount() == 3 && model.scopedCount() == 3 && model.stagedTracks().size() == 3
           && "the whole stick counts it again");
    std::cout << "case (staging outside the playlist is kept, not counted or saved) OK\n";

    model.unstageAll();
    model.setFilter(QString(), QString());
    model.stageAll();
    assert(model.stagedCount() == 3 && "no playlist picked: every track");
    std::cout << "case (no playlist: the whole stick) OK\n";

    // Unstage all is of the picked playlist too: the rows it hides are not
    // its to clear. Whatever is staged anywhere stays counted for the
    // guards, and can be staged again by identity in a new plan.
    model.setFilter(QString(), QString());
    model.stageAll();
    model.setFilter(QString(), QStringLiteral("Warmup"));
    model.unstageAll();
    assert(model.stagedCount() == 0 && model.stagedCountAll() == 1 && model.isStaged(2)
           && "only the playlist's rows are cleared");
    {
        auto copy = model.stagedAsShown();
        model.unstageEverything();
        assert(model.stagedCountAll() == 0 && "Clear takes the hidden rows too");
        model.restage(copy);
    }
    const auto keys = model.stagedAsShown();
    assert(keys.size() == 1);
    model.setProposals({proposal("Closer", {"Peak"}), proposal("Aria", {"Warmup"})});
    assert(model.stagedCountAll() == 0);
    model.restage(keys);
    assert(model.stagedCountAll() == 1 && model.isStaged(0) && !model.isStaged(1) && "found again by identity");
    std::cout << "case (Unstage all is of the playlist; outside rows found again) OK\n";

    // #460: staged again only for what its row said when it was ticked. A
    // conflict that came since is left, one it was ticked with is not.
    {
        const auto rated = [](int rating, bool conflict) {
            auto p = proposal("Aria", {"Warmup"});
            p.isNew = false;
            p.ratingOffered = true;
            p.replaced.rating = rating;
            p.replaced.conflict = conflict;
            p.replaced.each = {"rating " + std::to_string(rating)};
            return p;
        };
        const auto again = [&](const MetadataBackupProposal &ticked, const MetadataBackupProposal &now) {
            model.setProposals({ticked});
            model.setStaged(0, true);
            const auto shown = model.stagedAsShown();
            model.setProposals({now});
            const int left = model.restage(shown);
            assert(model.isStaged(0) == (left == 0));
            return left;
        };
        assert(again(rated(4, false), rated(4, true)) == 1 && "another stick's since");
        assert(again(rated(4, true), rated(2, true)) == 1 && "another value of another stick");
        assert(again(rated(4, true), rated(4, true)) == 0 && "ticked as it is");
        assert(again(rated(4, false), rated(2, false)) == 0 && "this stick's own: an ordinary update");
        std::cout << "case (a tick is for what the row said) OK\n";
    }

    // #460: a track that would replace what another stick may have brought is
    // left, in the picked playlist and counted; ticked by hand it stays
    // ticked. One that replaces this stick's own is an ordinary update.
    const auto replacing = [](const std::string &title, const std::string &playlist, auto what) {
        auto p = proposal(title, {playlist});
        p.isNew = false;
        p.storedCueCount = 4;
        what(p);
        return p;
    };
    model.setFilter(QString(), QString());
    model.setProposals({
        replacing("Aria", "Warmup", [](auto &p) { p.ratingOffered = true; }),
        replacing("Bloom", "Warmup", [](auto &p) {
            p.ratingOffered = p.ratingConflict = true;
            p.replaced.rating = 4;
            p.replaced.conflict = true;
        }),
        replacing("Closer", "Peak", [](auto &p) {
            p.commentOffered = p.commentConflict = p.playlistsOffered = true;
            p.replaced.comment = "peak time\nonly";
            p.replaced.conflict = true;
        }),
        replacing("Dusk", "Peak", [](auto &p) {
            p.cuesOffered = p.cuesConflict = p.ratingOffered = p.engineCuesOffered = p.playCountOffered = p.commentOffered = true;
            for (int pad = 1; pad <= 5; ++pad) {
                seabass::domain::CuePoint cue;
                cue.kind = seabass::domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = pad;
                cue.positionMs = pad * 10'000.0;
                p.stickTrack.cues.push_back(cue);
            }
            p.replaced.cues = 1;
            p.replaced.engineCues = 2;
            p.replaced.cueNames = 2;
            p.replaced.rating = 1;
            p.replaced.playCount = 9;
            p.replaced.comment = "late";
            p.replaced.conflict = true;
        }),
        replacing("Ember", "Peak", [](auto &p) {
            p.ratingOffered = p.ratingConflict = p.playCountOffered = true;
            p.replaced.rating = 4;
            p.replaced.playCount = 1;
        }),
        replacing("Frost", "Peak", [](auto &p) {
            p.cuesOffered = p.cuesConflict = p.playlistsOffered = true;
            p.replaced.cueNames = 1;
            p.replaced.playlists = true;
        }),
    });
    assert(model.stageAll() == 3 && model.isStaged(5) && "three would replace another stick's");
    assert(model.isStaged(0) && !model.isStaged(1) && !model.isStaged(2) && !model.isStaged(3) && model.isStaged(4));
    model.setStaged(1, true);
    assert(model.stageAll() == 2 && model.isStaged(1) && "ticked by hand, it stays");
    model.setFilter(QString(), QStringLiteral("Warmup"));
    assert(model.stageAll() == 0 && "none left in this playlist");
    model.setFilter(QString(), QString());
    std::cout << "case (Select All leaves what would replace another stick's) OK\n";

    const auto text = [&](int row, int role) { return model.data(model.index(row), role).toString(); };
    const auto is = [](const QString &said, const QString &wanted) {
        if (said != wanted) {
            std::cerr << "said:   " << said.toStdString() << "\nwanted: " << wanted.toStdString() << std::endl;
        }
        return said == wanted;
    };
    using Model = BackupProposalListModel;
    assert(is(text(0, Model::ChangeSummaryRole), QStringLiteral("rating")));
    assert(is(text(0, Model::ReplacesNoteRole), QString()));
    assert(is(text(1, Model::ChangeSummaryRole), QStringLiteral("replaces 4 stars")));
    assert(is(text(1, Model::ReplacesNoteRole), QStringLiteral("Backing up replaces what the backup has: its 4 stars. Some of that may come from another stick.")));
    assert(is(text(2, Model::ChangeSummaryRole), QStringLiteral("playlists, replaces the comment")));
    assert(is(text(2, Model::ReplacesNoteRole),
              QStringLiteral("Backing up replaces what the backup has: its comment “peak time only”. Some of that may come from another stick.")));
    assert(is(text(3, Model::ChangeSummaryRole),
              QStringLiteral("+1 cue, replaces 1 cue, 2 of Engine's own cues, 2 cue names, 1 star, 9 plays and the comment")));
    assert(is(text(3, Model::ReplacesNoteRole),
              QStringLiteral("Backing up replaces what the backup has: 1 of its 4 cues, 2 of Engine's own cues, the names of 2 "
                             "cues, its 1 star, its 9 plays and its comment “late”. Some of that may come from another stick.")));
    assert(is(text(4, Model::ChangeSummaryRole), QStringLiteral("replaces 4 stars and 1 play")));
    assert(is(text(4, Model::ReplacesNoteRole),
              QStringLiteral("Backing up replaces what the backup has: its 4 stars and its 1 play.")));
    assert(is(text(5, Model::ChangeSummaryRole), QStringLiteral("replaces 1 cue name and the playlists")));
    assert(is(text(5, Model::ReplacesNoteRole),
              QStringLiteral("Backing up replaces what the backup has: the name of 1 cue and its playlists.")));
    for (int row = 0; row < 6; ++row) {
        assert(model.data(model.index(row), Model::ReplacesAnotherSticksRole).toBool() == (row >= 1 && row <= 3));
    }
    std::cout << "case (the row names what goes) OK\n";
    return 0;
}
