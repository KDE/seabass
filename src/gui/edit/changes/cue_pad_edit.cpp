// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_pad_edit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include "domain/cue_origins.hpp"
#include "domain/local_restore.hpp"
#include "domain/engine_pad_colours.hpp"
#include "domain/free_pad.hpp"
#include "domain/mp3_lead_in.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"

namespace seabass::gui
{

namespace
{

using domain::CuePoint;
using infrastructure::rekordbox::PadInLists;

// rekordbox keeps whole milliseconds.
constexpr double SamePlaceWithinMs = 0.5;

// The pads whose old list is in the .DAT, and in every export.
constexpr int PadsOfOlderPlayers = 3;

bool isAt(const CuePoint &cue, double ms)
{
    return std::abs(cue.positionMs - ms) <= SamePlaceWithinMs;
}

std::string upper(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
    return text;
}

// Whether a library's cue has the name, or the colour, as a write of it
// would leave it. `cue` is Engine's, or of rekordbox's newer list.
bool isNamed(const CuePoint &cue, int pad, const std::string &name, bool engine)
{
    return cuePadName(pad, cue.comment) == (engine ? infrastructure::engine::engineCueLabel(name) : name);
}
bool isColoured(const CuePoint &cue, int pad, const std::string &color, bool engine)
{
    if (engine) {
        return upper(cue.color) == upper(color.empty() ? enginePadColour(pad) : color);
    }
    return upper(domain::hasColour(cue.color) ? cue.color : std::string()) == upper(color);
}

// Whether `is` says so of every cue that can have a name and a colour, one
// at least.
template <typename Is>
bool everywhere(const PadHeld &held, Is is)
{
    bool any = false;
    for (const auto &[cue, engine] : {std::pair<const std::optional<CuePoint> *, bool>{&held.rekordbox.newer, false},
                                      std::pair<const std::optional<CuePoint> *, bool>{&held.oneLibrary.newer, false},
                                      std::pair<const std::optional<CuePoint> *, bool>{&held.engine, true}}) {
        if (*cue) {
            any = true;
            if (!is(**cue, engine)) {
                return false;
            }
        }
    }
    return any;
}

bool isBackAtItsPlace(const PadEdit &edit, const PadHeld &held)
{
    for (const std::optional<CuePoint> *cue :
         {&held.rekordbox.newer, &held.rekordbox.older, &held.oneLibrary.newer, &held.oneLibrary.older, &held.engine}) {
        if (*cue && !isAt(**cue, edit.positionMs)) {
            return false;
        }
    }
    return held.any();
}

// Whether every library that lists the track has the cue `edit` sets.
bool isTheCueThere(const PadEdit &edit, const TrackRows &rows, const PadHeld &held)
{
    const auto listed = [](const CatalogRows &row) { return row.state == CatalogRows::State::Listed; };
    const auto lacks = [&](const PadInLists &lists) {
        return lists.twice || !lists.newer || lists.newer->isLoop || (!lists.older && edit.pad <= PadsOfOlderPlayers);
    };
    if ((listed(rows.rekordbox) && lacks(held.rekordbox)) || (listed(rows.oneLibrary) && lacks(held.oneLibrary))
        || (listed(rows.engine) && !held.engine)) {
        return false;
    }
    return isBackAtItsPlace(edit, held) && everywhere(held, [&](const CuePoint &cue, bool engine) {
               return isNamed(cue, edit.pad, edit.name.value_or(std::string()), engine)
                   && isColoured(cue, edit.pad, edit.color.value_or(std::string()), engine);
           });
}

PadEdit oneEdit(const PadEdit &first, const PadEdit &then)
{
    using Kind = PadEdit::Kind;
    // A pad split is never merged with another edit: CuePadController
    // refuses the second. Should one come, the later stands alone.
    if (splitsPad(then.kind) || splitsPad(first.kind)) {
        return then;
    }
    if (then.kind == Kind::Set || then.kind == Kind::Clear) {
        // A Set after a Clear is written over the cue still on the stick, so
        // OneLibrary's row of the pad stays, and its place in a hot cue bank
        // list with it: saved apart, the Clear would take both away.
        return then;
    }
    if (first.kind == Kind::Clear) {
        return first;
    }
    PadEdit both = first;
    if (then.kind == Kind::Move) {
        both.kind = first.kind == Kind::Label ? Kind::Move : first.kind;
        both.positionMs = then.positionMs;
    }
    if (then.name) {
        both.name = then.name;
    }
    if (then.color) {
        both.color = then.color;
    }
    return both;
}

// `staged` without what the stick has already, or nothing.
std::optional<StagedPad> whatChanges(StagedPad staged)
{
    using Kind = PadEdit::Kind;
    PadEdit &edit = staged.edit;
    const PadHeld &held = staged.held;
    if (splitsPad(edit.kind)) {
        return cueAndLoopOn(held) ? std::optional(std::move(staged)) : std::nullopt;
    }
    if (edit.kind == Kind::Clear) {
        return held.any() ? std::optional(std::move(staged)) : std::nullopt;
    }
    if (edit.kind == Kind::Set) {
        return isTheCueThere(edit, staged.rows, held) ? std::nullopt : std::optional(std::move(staged));
    }
    if (edit.name && everywhere(held, [&](const CuePoint &cue, bool engine) { return isNamed(cue, edit.pad, *edit.name, engine); })) {
        edit.name.reset();
    }
    if (edit.color
        && everywhere(held, [&](const CuePoint &cue, bool engine) { return isColoured(cue, edit.pad, *edit.color, engine); })) {
        edit.color.reset();
    }
    if (edit.kind == Kind::Move && isBackAtItsPlace(edit, held)) {
        edit.kind = Kind::Label;
        edit.positionMs = 0.0;
    }
    if (edit.kind == Kind::Label && !edit.name && !edit.color) {
        return std::nullopt;
    }
    return staged;
}

}  // namespace

bool splitsPad(PadEdit::Kind kind)
{
    return kind == PadEdit::Kind::MoveLoop || kind == PadEdit::Kind::KeepHot || kind == PadEdit::Kind::KeepLoop;
}

std::optional<CueAndLoop> cueAndLoopOn(const PadHeld &held)
{
    const PadInLists *libraries[] = {&held.rekordbox, &held.oneLibrary};
    std::optional<CueAndLoop> found;
    for (const PadInLists *lists : libraries) {
        if (!lists->any() && !lists->twice) {
            continue;
        }
        if (!lists->cueAndLoop() || !lists->newer) {
            return std::nullopt;
        }
        for (const auto &[hot, loop] : {std::pair{&lists->newer, &lists->newerLoop}, std::pair{&lists->older, &lists->olderLoop}}) {
            if (!*hot) {
                continue;
            }
            if (!found) {
                found = CueAndLoop{**hot, **loop};
                continue;
            }
            // One hot cue and one loop everywhere, as far apart as the reader
            // takes for one cue (rekordbox keeps one some 50 ms apart in its
            // two lists).
            constexpr double Within = domain::LocalRestorePlanner::PositionToleranceMs;
            if (std::abs((*hot)->positionMs - found->hot.positionMs) > Within
                || std::abs((*loop)->positionMs - found->loop.positionMs) > Within
                || std::abs((*loop)->loopEndMs - found->loop.loopEndMs) > Within) {
                return std::nullopt;
            }
        }
    }
    return found;
}

int firstFreePad(const std::array<PadHeld, 8> &held, int pad, const std::vector<int> &taken)
{
    std::array<bool, domain::FreePadCount> occupied{};
    for (int other = 1; other <= domain::FreePadCount; ++other) {
        occupied[static_cast<std::size_t>(other - 1)] = !held[static_cast<std::size_t>(other - 1)].isFree()
            || std::find(taken.begin(), taken.end(), other) != taken.end();
    }
    return domain::firstFreePad(occupied, pad);
}

bool mp3TimingChangedSince(const PadHeld &held, const TrackRows &rows)
{
    return held.mp3TimesCorrected != domain::MatchingPolicy::correctMp3CueTiming()
        && rows.engine.state == CatalogRows::State::Listed && domain::hasMp3Extension(rows.engine.spelling);
}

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

std::optional<StagedPad> mergePadEdits(const std::optional<StagedPad> &staged, const StagedPad &then)
{
    if (!staged) {
        return whatChanges({asWritten(then.edit), then.rows, then.held});
    }
    if (staged->edit.pad != then.edit.pad) {
        throw std::invalid_argument("mergePadEdits: edits of two pads");
    }
    return whatChanges({oneEdit(asWritten(staged->edit), asWritten(then.edit)), staged->rows, staged->held});
}

}  // namespace seabass::gui
