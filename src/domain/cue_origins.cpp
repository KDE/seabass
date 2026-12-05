// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cue_origins.hpp"

namespace seabass::domain
{

bool operator==(const CueOrigin &a, const CueOrigin &b)
{
    return a.library == b.library && a.origin.kind == b.origin.kind && a.origin.hotCueNumber == b.origin.hotCueNumber
        && a.origin.positionMs == b.origin.positionMs && a.origin.color == b.origin.color
        && a.origin.comment == b.origin.comment && a.origin.isLoop == b.origin.isLoop
        && a.origin.loopEndMs == b.origin.loopEndMs && a.lastMs == b.lastMs && a.lastEndMs == b.lastEndMs
        && a.movedBy == b.movedBy && a.firstUnix == b.firstUnix && a.lastUnix == b.lastUnix;
}

// Not written yet (#192): records nothing.
CueOrigins withCueMoves(const CueOrigins &record, const std::string &, const std::vector<CuePoint> &,
                        const std::vector<CuePoint> &, const std::string &, std::int64_t)
{
    return record;
}

CueOriginsRestore restoredCues(const CueOrigins &, const std::string &, const std::vector<CuePoint> &now)
{
    return {now, 0};
}

}  // namespace seabass::domain
