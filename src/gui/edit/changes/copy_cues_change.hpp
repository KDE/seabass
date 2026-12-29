// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <utility>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// The one copy of a duplicate group that has the cues, and every other
// copy they are to be written onto.
struct DuplicatesCopyOp
{
    domain::Track source;
    std::vector<domain::Track> targets;
    // Parallel to targets: what to add to a source cue's position to put
    // it on that target's timeline (domain::cueShiftBetween()). A target
    // without an entry is taken to line up with the source as it is.
    std::vector<double> targetShiftMs;
};

// One duplicate group: copy the chosen copy's cues onto every other copy.
class CopyCuesChange : public PendingChange
{
public:
    CopyCuesChange(QString format, QString path, QString groupKey, DuplicatesCopyOp op);

    QString id() const override;
    QString description() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_path}; }
    std::vector<NumberedRow> rowsByNumber() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // Reads the source and every copy it writes again, before the save
    // writes anything (#424): one that changed on the stick since the
    // group was chosen leaves the whole group alone.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override { return !m_changedSinceStaged.empty(); }

private:
    QString m_format;
    QString m_path;
    QString m_groupKey;
    DuplicatesCopyOp m_op;
    // Parallel to m_op.targets: the source's cues as they go onto that
    // target, moved by its shift, without the ones that would land off
    // either end of it (domain::movedCues()). The target's own in the first
    // second stay (domain::writtenOverStartCues()): apply() adds the ones
    // it has then.
    std::vector<std::vector<domain::CuePoint>> m_targetCues;
    std::vector<int> m_leftOutOf;  // by target
    std::vector<int> m_startCuesReplacedOf;  // by target, as scanned
    int m_cuesLeftOut = 0;
    int m_startCuesReplaced = 0;
    bool m_anyMoved = false;
    // The tracks beforeSave() found changed on the stick since staging, or
    // could not read again (#424), with what it found.
    std::vector<std::pair<domain::Track, SinceStaged>> m_changedSinceStaged;
};

}  // namespace seabass::gui
