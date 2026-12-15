// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief One beat of a beat grid: Beat.

#pragma once

#include "musicanalyze/export.hpp"

namespace musicanalyze
{

/// A Beat's beatInBar where the source does not say which beat of the bar
/// it is.
/// \since 0.9
inline constexpr int UnknownBeatInBar = 0;

/// One beat of a track's beat grid.
struct MUSICANALYZE_EXPORT Beat
{
    /// From the first sample of the audio.
    double timeMs = 0.0;
    /// 1 to 4, 1 being the downbeat; UnknownBeatInBar where the source
    /// does not say.
    int beatInBar = UnknownBeatInBar;
};

}  // namespace musicanalyze
