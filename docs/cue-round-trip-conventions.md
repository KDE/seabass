<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Cue round-trip conventions, compared with dj-data-converter (#51)

dj-data-converter (Traktor to rekordbox and back) documents three cue
round-trip conventions in its README's "Conversion Rules" and
`src/converter/rekordbox/position_mark.clj`. This note records what
Seabass does with each when it syncs rekordbox, OneLibrary and Engine
cues, what was adopted, and where we deliberately differ.

## Adopted: a loop's end is clamped to its start

dj-data-converter clamps a position mark whose `End` lies before its
`Start` (`end-not-before-start`). Seabass now does the same wherever a
loop is read: rekordbox's ANLZ lists (PCO2 and the legacy PCOB ones),
OneLibrary's cue table, Engine's loop slots and the local metadata
store all go through `domain::clampLoopEndToStart()`
(`src/domain/track.hpp`). A turned-round loop therefore reads as a
zero-length loop at its start in every format, two sticks holding it
compare as holding the same cue (`sameCuePlace`), and no sync plans a
difference between them. The XML export had already written
`End = max(Start, End)`; the other writers now never see an inverted
loop either, because every cue they are handed was read through the
clamp. Test: `cue_loop_end_clamp_test`.

The second half of the same convention, "a mark with an end is a loop,
one without is a cue", is what Seabass already does where the format
gives a choice: OneLibrary's cue table has no type column, and a row
whose `outUsec` lies beyond its `inUsec` reads as a loop whether or not
`isActiveLoop` is set; rekordbox's ANLZ entries carry an explicit type
byte (`cue_entry_type`), which stays authoritative there.

## Deliberately different: no memory cue beside every hot cue

dj-data-converter writes a non-indexed memory cue tagged `[djdc]` next
to every hot cue it writes to rekordbox, and removes exactly those tags
on the way back. Seabass does not: every format it syncs between
(rekordbox's ANLZ lists, OneLibrary's cue table, Engine's pads) has real
hot-cue and memory-cue slots of its own, so a second, duplicate memory
cue beside each hot cue would show up as clutter on the player and
double the cue count, and there is no foreign cue model to convert to
that would need the duplicate. Seabass's way back is matched by pad and
position (`cuesFromEngine`), not by a name tag.

## Deliberately different: no dropping of a memory cue at a hot cue's place

dj-data-converter skips a memory cue when a hot cue of the same type
sits at the same position, to avoid the clutter its own write side
adds. Seabass keeps both: rekordbox itself stores one cue in both lists
when a pad is made from a marker, every format Seabass writes has a real
slot for each, and dropping the memory cue would lose the colour and
comment that only the memory-list entry carries. Where the two would
collide -- Engine's eight pads -- the translation already gives a
memory cue at a hot cue's place no second pad
(`translateCuesForEngine`).

Colour is carried, never compared, in both directions (out of scope for
this comparison by design): dj-data-converter's Traktor-type to
rekordbox-colour table is reference only.
