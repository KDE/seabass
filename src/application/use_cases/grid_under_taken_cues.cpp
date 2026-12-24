// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/grid_under_taken_cues.hpp"

#include <exception>

namespace seabass::application
{

std::vector<double> engineBeatsOnRekordboxTimeline(const std::vector<domain::Beat> &engineBeats, double leadInShiftMs)
{
    std::vector<double> beats;
    beats.reserve(engineBeats.size());
    for (const domain::Beat &beat : engineBeats) {
        beats.push_back(beat.timeMs + leadInShiftMs);
    }
    return beats;
}

double engineBeatsShiftMs(double fileShiftMs, bool rowHasRekordboxImportMark)
{
    (void)rowHasRekordboxImportMark;
    return fileShiftMs;
}

GridOverCues engineGridUnderTakenCues(const std::vector<domain::CuePoint> &cues,
                                      const std::vector<double> &cuesGridBeats, const EngineGridToCheck &engine,
                                      double leadInShiftMs)
{
    if (!engine.present) {
        return GridOverCues::GoesIn;
    }
    // Not at a rate worked out from the tempo: a row whose tempo is half or
    // double its grid's would have every beat elsewhere.
    if (engine.beats.size() < 2 || !engine.rateRecorded) {
        return GridOverCues::CannotTell;
    }
    try {
        return gridOverCues(cues, cuesGridBeats, engineBeatsOnRekordboxTimeline(engine.beats, leadInShiftMs));
    } catch (const std::exception &) {
        return GridOverCues::CannotTell;
    }
}

int cuesTakenOffTheBeat(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                        const std::vector<double> &newBeats)
{
    int off = 0;
    for (const domain::CuePoint &cue : cues) {
        off += gridOverCues({cue}, cuesGridBeats, newBeats) == GridOverCues::OffTheBeat ? 1 : 0;
    }
    return off;
}

}  // namespace seabass::application
