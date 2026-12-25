// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Two edits of one hot cue pad made into one (#102, mergePadEdits()): every
// pair of kinds, and what is left to stage when the pad is back as the stick
// has it. No stick and no file.

#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/cue_pad_edit.hpp"

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using Kind = PadEdit::Kind;
using Text = std::optional<std::string>;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

constexpr int Pad = 3;

CuePoint cueAt(double ms, std::string name, std::string color)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = Pad;
    cue.positionMs = ms;
    cue.comment = std::move(name);
    cue.color = std::move(color);
    return cue;
}

// One cue in every library: the older players' lists without its name and
// colour, Engine's where its samples put it.
PadHeld heldAt(double ms, const std::string &name, const std::string &color, const std::string &engineName,
               const std::string &engineColor)
{
    PadHeld held;
    held.rekordbox.newer = cueAt(ms, name, color);
    held.rekordbox.older = cueAt(ms, {}, {});
    held.oneLibrary = held.rekordbox;
    held.engine = cueAt(ms + 0.2, engineName, engineColor);
    return held;
}

TrackRows listed(const std::string &spelling = "track")
{
    TrackRows rows;
    for (CatalogRows *row : {&rows.rekordbox, &rows.oneLibrary, &rows.engine}) {
        row->state = CatalogRows::State::Listed;
        row->spelling = spelling;
        row->ids = {1};
    }
    return rows;
}

PadEdit set(double ms, Text name = {}, Text color = {}) { return {Kind::Set, Pad, ms, std::move(name), std::move(color)}; }
PadEdit move(double ms, Text name = {}, Text color = {}) { return {Kind::Move, Pad, ms, std::move(name), std::move(color)}; }
PadEdit label(Text name, Text color = {}) { return {Kind::Label, Pad, 0.0, std::move(name), std::move(color)}; }
PadEdit clear() { return {Kind::Clear, Pad, 0.0, {}, {}}; }

// "Move 3000 name=Neu", or "nothing".
std::string said(const std::optional<StagedPad> &staged)
{
    if (!staged) {
        return "nothing";
    }
    const PadEdit &edit = staged->edit;
    std::string out = edit.kind == Kind::Set ? "Set" : edit.kind == Kind::Move ? "Move" : edit.kind == Kind::Clear ? "Clear" : "Label";
    if (edit.kind == Kind::Set || edit.kind == Kind::Move) {
        out += " " + std::to_string(static_cast<int>(edit.positionMs));
    }
    return out + (edit.name ? " name=" + *edit.name : "") + (edit.color ? " colour=" + *edit.color : "");
}

// The edits one after the other, each merged into what the last left.
std::optional<StagedPad> after(const std::vector<PadEdit> &edits, const PadHeld &held, const TrackRows &rows = listed())
{
    std::optional<StagedPad> staged;
    for (const PadEdit &edit : edits) {
        staged = mergePadEdits(staged, {edit, rows, held});
    }
    return staged;
}

void becomes(const std::vector<PadEdit> &edits, const PadHeld &held, const std::string &wanted, const std::string &what)
{
    const std::string is = said(after(edits, held));
    check(is == wanted, what + ": \"" + wanted + "\", not \"" + is + "\"");
}

void mergeTable()
{
    const PadHeld taken = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    const PadHeld freePad;

    becomes({set(2000)}, freePad, "Set 2000", "one edit alone");
    becomes({move(2000)}, taken, "Move 2000", "one Move alone");
    becomes({clear()}, taken, "Clear", "one Clear alone");
    becomes({label("Neu")}, taken, "Label name=Neu", "one Label alone");

    becomes({set(2000, "Neu", "#10B176"), move(3000)}, freePad, "Set 3000 name=Neu colour=#10B176", "Set, Move");
    becomes({set(2000), label("Neu")}, freePad, "Set 2000 name=Neu", "Set, name");
    becomes({set(2000, "Neu"), label({}, "#10B176")}, taken, "Set 2000 name=Neu colour=#10B176", "Set, colour");
    becomes({set(2000), clear()}, freePad, "nothing", "Set on a free pad, Clear");
    becomes({set(2000), clear()}, taken, "Clear", "Set on a taken pad, Clear");
    becomes({set(2000, "Neu"), set(3000)}, taken, "Set 3000", "Set, Set");

    becomes({move(2000), move(3000)}, taken, "Move 3000", "Move, Move");
    becomes({move(2000), move(1000)}, taken, "nothing", "Move, and back");
    becomes({move(2000), label("Neu")}, taken, "Move 2000 name=Neu", "Move, name");
    becomes({move(2000), label({}, "#10B176")}, taken, "Move 2000 colour=#10B176", "Move, colour");
    becomes({move(2000), label("Neu"), move(1000)}, taken, "Label name=Neu", "Move, name, and back");
    becomes({move(2000), clear()}, taken, "Clear", "Move, Clear");
    becomes({move(2000), set(3000)}, taken, "Set 3000", "Move, Set");

    becomes({label("Neu"), move(2000)}, taken, "Move 2000 name=Neu", "name, Move");
    becomes({label("Neu"), label({}, "#10B176")}, taken, "Label name=Neu colour=#10B176", "name, colour");
    becomes({label("Neu"), label("Neuer")}, taken, "Label name=Neuer", "name, name");
    becomes({label("Neu", "#10B176"), label("Alt")}, taken, "Label colour=#10B176", "both, and the name back");
    becomes({label("Neu"), label("Alt")}, taken, "nothing", "name, and back");
    becomes({label("Neu"), clear()}, taken, "Clear", "name, Clear");
    becomes({label("Neu"), set(2000)}, taken, "Set 2000", "name, Set");

    becomes({clear(), set(2000)}, taken, "Set 2000", "Clear, Set");
    becomes({clear(), set(1000, "Alt", "#305aff")}, taken, "nothing", "Clear, and the same cue set again");
    becomes({clear(), set(1000, "Alt")}, taken, "Set 1000 name=Alt", "Clear, and the cue set again without its colour");
    becomes({clear(), move(2000)}, taken, "Clear", "Clear, Move: nothing there to move");
    becomes({clear(), label("Neu")}, taken, "Clear", "Clear, name: nothing there to name");
    becomes({clear(), clear()}, taken, "Clear", "Clear, Clear");
    becomes({clear()}, freePad, "nothing", "Clear on a free pad");
}

// What the first edit saw counts, whatever the second brings.
void heldOfTheFirst()
{
    const PadHeld first = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    const PadHeld second = heldAt(5000.0, "Fremd", "#E0641B", "Fremd", "#E0641B");
    const auto both = mergePadEdits(StagedPad{move(2000), listed("first"), first}, {move(3000), listed("second"), second});
    check(both && both->held.engine && both->held.engine->positionMs == 1000.2 && both->held.rekordbox.newer
              && both->held.rekordbox.newer->comment == "Alt",
          "what the pad held is the first edit's");
    check(both && both->rows.rekordbox.spelling == "first", "and where the track is listed");
    const auto back = mergePadEdits(StagedPad{move(2000), listed(), first}, {move(1000), listed(), second});
    check(!back, "back is where the first edit saw it: " + said(back));
    const auto there = mergePadEdits(StagedPad{move(2000), listed(), first}, {move(5000), listed(), second});
    check(said(there) == "Move 5000", "where it is by now is no way back: " + said(there));
    try {
        PadEdit other = clear();
        other.pad = 4;
        (void)mergePadEdits(StagedPad{move(2000), listed(), first}, {other, listed(), second});
        check(false, "two pads are not one edit");
    } catch (const std::invalid_argument &) {
    }
}

// What each library has decides whether there is anything to write.
void asTheStickHasIt()
{
    // No name, and no colour: Engine has its words and its pad's colour.
    const PadHeld plain = heldAt(1000.0, {}, "#000000", "Cue 3", "#AA55C4");
    becomes({label("Cue 3")}, plain, "nothing", "\"Cue 3\" is no name");
    becomes({label("Cue 4")}, plain, "Label name=Cue 4", "\"Cue 4\" on pad 3 is one");
    becomes({label({}, "")}, plain, "nothing", "no colour where there is none");
    becomes({label({}, "#000000")}, plain, "nothing", "black is no colour");
    becomes({set(1000)}, plain, "nothing", "a new cue as the one there");
    PadHeld unlit = plain;
    unlit.engine->color.clear();
    becomes({label({}, "")}, unlit, "Label colour=", "Engine's cue without a colour gets the pad's");
    becomes({label("Zwei\r\nZeilen\n")}, plain, "Label name=Zwei Zeilen ", "line breaks are spaces");

    // One library has another name.
    const PadHeld names = heldAt(1000.0, "Alt", "#305AFF", "Anders", "#305AFF");
    becomes({label("Alt")}, names, "Label name=Alt", "a name one library lacks");

    // Engine cuts a name at 255 bytes.
    const std::string longName(300, 'a');
    becomes({label(longName)}, heldAt(1000.0, longName, {}, longName.substr(0, 255), {}), "nothing", "a long name each has as it can");

    // The two lists of an export 52 ms apart: no one place to go back to,
    // and a new name says nothing of either.
    PadHeld apart = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    apart.rekordbox.older->positionMs = 1052.0;
    becomes({move(2000), move(1000)}, apart, "Move 1000", "back at one of two places");
    becomes({label("Neu")}, apart, "Label name=Neu", "a name for a cue at two places");

    // A library lists the track without the cue, or for newer players only.
    PadHeld lacking = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    lacking.oneLibrary = {};
    becomes({set(1000, "Alt", "#305AFF")}, lacking, "Set 1000 name=Alt colour=#305AFF", "a cue one library lacks");
    becomes({move(2000), move(1000)}, lacking, "nothing", "a Move back adds none there");
    TrackRows without = listed();
    without.oneLibrary = {};
    check(!after({set(1000, "Alt", "#305AFF")}, lacking, without), "a library that does not list the track lacks nothing");
    PadHeld newerOnly = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    newerOnly.rekordbox.older.reset();
    becomes({set(1000, "Alt", "#305AFF")}, newerOnly, "Set 1000 name=Alt colour=#305AFF", "a cue older players lack");
    // One of the two has to go, so there is something to write.
    PadHeld twice = heldAt(1000.0, "Alt", "#305AFF", "Alt", "#305AFF");
    twice.oneLibrary.twice = true;
    becomes({set(1000, "Alt", "#305AFF")}, twice, "Set 1000 name=Alt colour=#305AFF", "a cue one list has twice");
}

}  // namespace

int main()
{
    for (const auto &[name, run] : std::vector<std::pair<const char *, void (*)()>>{
             {"mergeTable", mergeTable}, {"heldOfTheFirst", heldOfTheFirst}, {"asTheStickHasIt", asTheStickHasIt}}) {
        const int before = failures;
        run();
        std::cout << name << (failures == before ? ": passed" : ": FAILED") << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
