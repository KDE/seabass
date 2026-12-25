// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_pad_edit.hpp"

#include <cstdio>

#include "domain/cue_origins.hpp"
#include "domain/engine_pad_colours.hpp"

namespace seabass::gui
{

using domain::CuePoint;

std::string enginePadColour(int pad)
{
    const domain::PadColour colour = domain::engineDefaultPadColour(pad);
    char hex[8];
    std::snprintf(hex, sizeof(hex), "#%02X%02X%02X", colour.r, colour.g, colour.b);
    return hex;
}

std::string cuePadName(int pad, const std::string &name)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    const std::string text = domain::withoutTrailingNuls(name);
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
            continue;
        }
        cue.comment += text[i] == '\r' || text[i] == '\n' ? ' ' : text[i];
    }
    return domain::isEngineDefaultCueName(cue) ? std::string() : cue.comment;
}

PadEdit asWritten(PadEdit edit)
{
    if (edit.name) {
        edit.name = cuePadName(edit.pad, *edit.name);
    }
    if (edit.color && !domain::hasColour(*edit.color)) {
        edit.color = std::string();
    }
    return edit;
}

}  // namespace seabass::gui
