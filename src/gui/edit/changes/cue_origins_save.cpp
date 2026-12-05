// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_origins_save.hpp"

namespace seabass::gui
{

// Not written yet (#192).
std::string cueOriginsKeyOf(const std::string &, const domain::Track &)
{
    return {};
}

std::string cueOriginsFileOf(const std::string &, const domain::Track &)
{
    return {};
}

void recordCueMoves(SaveContext &, const std::string &, const domain::Track &, const std::string &,
                    const std::vector<domain::CuePoint> &, const std::vector<domain::CuePoint> &, const std::string &)
{
}

}  // namespace seabass::gui
