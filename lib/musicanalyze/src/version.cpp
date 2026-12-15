// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/version.hpp"

#include "musicanalyze/experimental/mix.hpp"

#define MUSICANALYZE_TEXT_OF(x) #x
#define MUSICANALYZE_TEXT(x) MUSICANALYZE_TEXT_OF(x)

namespace musicanalyze
{

const char *version()
{
    return MUSICANALYZE_TEXT(MUSICANALYZE_VERSION_MAJOR) "." MUSICANALYZE_TEXT(MUSICANALYZE_VERSION_MINOR) "." MUSICANALYZE_TEXT(
        MUSICANALYZE_VERSION_PATCH);
}

bool Revisions::operator==(const Revisions &other) const = default;

int versionNumber()
{
    return MUSICANALYZE_VERSION;
}

Revisions revisions()
{
    return Revisions{GridRevision, KeyRevision, WaveformRevision};
}

namespace experimental
{

int mixRevision()
{
    return MixRevision;
}

}  // namespace experimental

}  // namespace musicanalyze
