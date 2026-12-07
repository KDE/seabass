// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <vector>

#include "domain/track.hpp"
#include "gui/edit/changes/align_cues_change.hpp"

namespace seabass::gui
{

// One catalog row's cue points put back where the DJ first set them
// (#192, "Cue points Seabass moved"): the row's whole cue list written
// again with the chosen cues at their first place, colour and name as the
// record holds them (domain::restoredCues()).
//
// `restored` is that list as the page worked it out from the row's cues
// as read and the record it read, on the library's own timeline (Engine's
// for an Engine row, whose cues as read are `gridShiftMs` later), exactly
// as AlignCuesChange takes its list; `count` is how many cue points go
// back. Everything else is AlignCuesChange's: the cues checked again at
// Save (moved on a player since the page read them: the row is left
// alone and the summary says so), backups and Undo Last Save, the
// OneLibrary rows naming the same analysis files kept in step.
//
// The record is continued, never started: each line whose cue goes back
// gets its last place set to the first one, by "put-back"
// (domain::CueOriginLines::ContinueOnly), so the line says the cue is
// where the DJ put it and a later move of Seabass's still finds it.
//
// Its own editor ("cue-origins"): like Align Cue Points, each change
// carries a row's whole cue list as it was read.
class PutBackCuesChange : public AlignCuesChange
{
public:
    PutBackCuesChange(QString path, domain::Track track, std::vector<domain::CuePoint> restored, double gridShiftMs,
                      int count);

    static QString idFor(const domain::Track &track);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString verb() const override;
};

}  // namespace seabass::gui
