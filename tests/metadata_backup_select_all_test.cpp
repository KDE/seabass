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
        auto copy = model.stagedKeys();
        model.unstageEverything();
        assert(model.stagedCountAll() == 0 && "Clear takes the hidden rows too");
        model.restage(copy);
    }
    const auto keys = model.stagedKeys();
    assert(keys.size() == 1);
    model.setProposals({proposal("Closer", {"Peak"}), proposal("Aria", {"Warmup"})});
    assert(model.stagedCountAll() == 0);
    model.restage(keys);
    assert(model.stagedCountAll() == 1 && model.isStaged(0) && !model.isStaged(1) && "found again by identity");
    std::cout << "case (Unstage all is of the playlist; outside rows found again) OK\n";
    return 0;
}
