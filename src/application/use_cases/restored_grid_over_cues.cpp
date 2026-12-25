// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/restored_grid_over_cues.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <utility>

#include "domain/cue_tolerance.hpp"

namespace seabass::application
{

namespace
{

// One place in both, as rekordbox stores places, a loop's end too.
bool sameStoredPlace(const domain::CuePoint &a, const domain::CuePoint &b)
{
    const auto near = [](double x, double y) { return std::abs(domain::storedCueMs(x) - domain::storedCueMs(y)) <= 1.0; };
    return near(a.positionMs, b.positionMs) && a.isLoop == b.isLoop && (!a.isLoop || near(a.loopEndMs, b.loopEndMs));
}

// `cues` without those the restored grid brings along (`sourceCues`).
std::vector<domain::CuePoint> notTheGridsOwn(std::vector<domain::CuePoint> cues,
                                             const std::vector<domain::CuePoint> &sourceCues)
{
    std::erase_if(cues, [&](const domain::CuePoint &cue) {
        return std::any_of(sourceCues.begin(), sourceCues.end(),
                           [&](const domain::CuePoint &own) { return sameStoredPlace(cue, own); });
    });
    return cues;
}

std::vector<double> msOf(const std::vector<domain::Beat> &beats)
{
    std::vector<double> ms;
    ms.reserve(beats.size());
    for (const domain::Beat &beat : beats) {
        ms.push_back(beat.timeMs);
    }
    return ms;
}

// The row as the shared check reads it, read once: its cue points without
// the restored grid's own, or the ones the caller says it will have.
class RowAsRestored : public EngineRowGridAndCues
{
public:
    RowAsRestored(EngineRowGridAndCues &row, const std::vector<domain::CuePoint> &sourceCues,
                  const std::optional<std::vector<domain::CuePoint>> &cuesNow)
        : m_row(row), m_sourceCues(sourceCues), m_cuesNow(cuesNow)
    {
    }
    EngineGridAndCues gridAndCuesOf(const std::string &engineTrackId) override
    {
        EngineGridAndCues answer = m_row.gridAndCuesOf(engineTrackId);
        if (answer.hasGrid && answer.cues && m_cuesNow) {
            answer.cues = *m_cuesNow;
        }
        if (answer.cues) {
            answer.cues = notTheGridsOwn(std::move(*answer.cues), m_sourceCues);
        }
        m_read = answer;
        return answer;
    }
    const std::optional<EngineGridAndCues> &read() const { return m_read; }

private:
    EngineRowGridAndCues &m_row;
    const std::vector<domain::CuePoint> &m_sourceCues;
    const std::optional<std::vector<domain::CuePoint>> &m_cuesNow;
    std::optional<EngineGridAndCues> m_read;
};

}  // namespace

int cuesOffBeat(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                const std::vector<double> &newBeats)
{
    if (cuesGridBeats.size() < 2) {
        return 0;
    }
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [&](const domain::CuePoint &cue) {
        return gridOverCues({cue}, cuesGridBeats, newBeats) == GridOverCues::OffTheBeat;
    }));
}

RestoredGridFinding restoredGridFinding(EngineRowGridAndCues &row, const std::string &engineTrackId,
                                        const std::vector<domain::CuePoint> &sourceCues,
                                        const std::vector<domain::Beat> &restoredBeats,
                                        const std::optional<std::vector<domain::CuePoint>> &cuesNow)
{
    RowAsRestored asRestored(row, sourceCues, cuesNow);
    RestoredGridFinding finding;
    finding.over = gridOverRowsCues(asRestored, engineTrackId, {}, restoredBeats);
    finding.restoredHasNoGrid = restoredBeats.size() < 2;
    if (finding.over == GridOverCues::OffTheBeat) {
        const EngineGridAndCues &read = *asRestored.read();
        finding.cuesOffBeat = cuesOffBeat(withoutMainCueAt(read.cues.value_or(std::vector<domain::CuePoint>{}),
                                                           read.untouchedMainCueMs),
                                          read.beatsMs, msOf(restoredBeats));
        // gridOverRowsCues() said one would be: never "0 cue points".
        finding.cuesOffBeat = std::max(finding.cuesOffBeat, 1);
    }
    return finding;
}

GridOverCues restoredGridOverCues(EngineRowGridAndCues &row, const std::string &engineTrackId,
                                  const std::vector<domain::CuePoint> &sourceCues,
                                  const std::vector<domain::Beat> &restoredBeats)
{
    return restoredGridFinding(row, engineTrackId, sourceCues, restoredBeats).over;
}

RestoredGridFinding restoredGridFinding(const std::vector<domain::CuePoint> &cuesNow,
                                        const std::vector<domain::CuePoint> &sourceCues,
                                        const std::vector<double> &todaysBeats,
                                        const std::vector<double> &restoredBeats)
{
    RestoredGridFinding finding;
    if (todaysBeats.size() < 2) {
        return finding;  // no grid today: no cue point was set against one
    }
    try {
        const std::vector<domain::CuePoint> cues = notTheGridsOwn(cuesNow, sourceCues);
        finding.over = gridOverCues(cues, todaysBeats, restoredBeats);
        finding.restoredHasNoGrid = restoredBeats.size() < 2;
        if (finding.over == GridOverCues::OffTheBeat) {
            finding.cuesOffBeat = std::max(cuesOffBeat(cues, todaysBeats, restoredBeats), 1);
        }
    } catch (const std::exception &) {
        finding = {GridOverCues::CannotTell, 0};
    }
    return finding;
}

std::string gridOverCuesReason(const RestoredGridFinding &finding, const std::string &whose)
{
    switch (finding.over) {
    case GridOverCues::GoesIn:
        return {};
    case GridOverCues::OffTheBeat:
        if (finding.restoredHasNoGrid) {
            return "what goes back has no beat grid, so "
                + (finding.cuesOffBeat == 1 ? std::string("1 cue point") : std::to_string(finding.cuesOffBeat) + " cue points")
                + " set on today's grid would be left off the beat";
        }
        return whose + " would move the beat under "
            + (finding.cuesOffBeat == 1 ? std::string("1 cue point") : std::to_string(finding.cuesOffBeat) + " cue points")
            + " set on today's grid";
    case GridOverCues::CannotTell:
        return "it could not be compared with the cue points on the track";
    }
    return {};
}

bool anywayCovers(const RestoredGridFinding &finding, int upTo)
{
    switch (finding.over) {
    case GridOverCues::GoesIn:
        return true;
    case GridOverCues::OffTheBeat:
        return finding.cuesOffBeat <= upTo;
    case GridOverCues::CannotTell:
        return upTo == std::numeric_limits<int>::max();
    }
    return false;
}

void addFinding(RestoredGridFinding &worst, const RestoredGridFinding &one)
{
    if (one.over == GridOverCues::OffTheBeat) {
        worst.restoredHasNoGrid =
            (worst.over == GridOverCues::OffTheBeat ? worst.restoredHasNoGrid : true) && one.restoredHasNoGrid;
    }
    if (one.over == GridOverCues::CannotTell || (one.over == GridOverCues::OffTheBeat && worst.over == GridOverCues::GoesIn)) {
        worst.over = one.over;
    }
    if (worst.over == GridOverCues::OffTheBeat) {
        worst.cuesOffBeat = std::max(worst.cuesOffBeat, one.over == GridOverCues::OffTheBeat ? one.cuesOffBeat : 0);
    } else {
        worst.cuesOffBeat = 0;
        worst.restoredHasNoGrid = false;
    }
}

std::string gridOverCuesReason(const RestoredGridFinding &finding, const std::string &whose, int upTo)
{
    std::string reason = gridOverCuesReason(finding, whose);
    if (finding.over == GridOverCues::OffTheBeat && !anywayCovers(finding, upTo)) {
        reason += ", more than the " + std::to_string(upTo) + " it was to be restored anyway for";
    }
    return reason;
}

}  // namespace seabass::application
