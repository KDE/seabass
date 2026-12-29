// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "domain/engine_tag_tree.hpp"
#include "domain/recorded_my_tags.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Brings rekordbox's My Tags to Engine (#369): the playlists of the tree
// (infrastructure/engine/engine_tag_tree.hpp) and the tracks in them, all
// through the save's Engine session, and the stick's marks of which playlists
// they are. Before the first of it the record's companion notes that tags are
// being changed (noteTagsBeingWritten()); the Sync's record takes the note
// away again (SaveContext::readTagsAfterCommit(), which the stager asks for).
//
// Staged after the tracks it puts in are in Engine, and before the playlists:
// it gives up the name "My Tags" to a rekordbox playlist of that name.
class EngineTagTreeChange : public PendingChange
{
public:
    struct Member
    {
        domain::MyTagName tag;
        std::string filePath;  // absolute, as Engine's row names it
        std::string title;     // for the note when it is left out

        bool operator==(const Member &) const = default;
    };
    struct Edits
    {
        domain::EngineTagTreeEdits tree;
        std::vector<Member> add;
        std::vector<Member> remove;
        // A file's place in rekordbox's collection, of the tagged tracks.
        std::map<std::string, std::int64_t> placeOf;
    };

    EngineTagTreeChange(QString enginePath, Edits edits, int itemCountHint);

    static QString idFor();

    QString id() const override { return idFor(); }
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    int unitsWritten() const override { return m_changed; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_enginePath;
    Edits m_edits;
    int m_itemCountHint = 1;
    int m_changed = 0;  // playlists made, renamed or gone, and tags with other tracks
};

}  // namespace seabass::gui
