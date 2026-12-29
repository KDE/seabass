<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Sync after Rekordbox Export

Bring the Engine library in line with the latest changes after a
Rekordbox export. Issue #73. Plan written 2026-10-09 against master at
dcb18a17, every claim checked against the source that day; the file and
line references are to that tree.

## The problem

A DJ adds tracks and edits playlists in rekordbox, exports to the stick,
and the Engine side of the same stick stays as it was. Nothing closes
that gap:

- rekordbox's export regenerates `export.pdb`, `exportLibrary.db` and the
  ANLZ files of the exported tracks from master.db. New tracks and
  playlists exist on the rekordbox side only.
- The player does not catch up. Engine OS 5.0.4's "update the Rekordbox
  library" prompt adds nothing: measured on the Prime 4 on 2026-10-03
  (`tools/engine-import-probe.sh`, round 2: rekordbox rows with cues and
  metadata but no Engine row; 21 of 21 cases KEPT, the counter levelled,
  `project/evidence/engine-import-probe-2026-10-03-round2`).
- Seabass does not catch up. Sync Cue Points matches tracks both sides
  have and ignores the rest. Library Health's playlist alignment adds a
  track to Engine's copy of a playlist only if Engine already lists the
  file (`src/domain/playlist_sync.hpp`, by design). Create Engine
  Library builds from scratch and its card is hidden once an Engine
  library exists. Compare Playlists shows the gap and closes nothing.
- The stick card already notices. The "Sync Needed" badge fires when
  `export.pdb`'s sequence differs from
  `Information.lastRekordBoxLibraryImportReadCounter`
  (`src/infrastructure/engine/engine_import_state.hpp`), which is
  "rekordbox wrote this stick since Engine last saw it". It leads to Sync
  Cue Points, the wrong page for a new track.

Sebastian's rule for the feature, 2026-10-09: sync everything rekordbox
updated, tracks added and removed, playlists created, deleted and
renamed, playlist membership, metadata. Show all of it, checked by
default. Except where applying rekordbox's state would overwrite
something Engine has that rekordbox only lacks because its export
regenerated the stick from master.db, above all cues Seabass had synced
from Engine earlier: those go the other way, back onto the rekordbox
side, also checked. Anything whose provenance is unknown is a conflict
the user decides, with the reason said (the "unsure means conflict"
rule, 2026-10-04).

## The question everything hangs on: what did rekordbox change?

A state diff between the two catalogs says that they differ, not who
changed what. The feature needs direction per item, and neither format
records it:

- Seabass stores nothing usable today. `application::catalogDigest`
  hashes tracks on demand and is never persisted. `LibraryFingerprint`
  is a bottom-k sample that estimates containment and cannot list
  items. `LocalCueStore` keeps only tracks with cues and no playlists.
  `MetadataStore` merges across sticks, later edit wins, and cannot say
  what one stick's rekordbox looked like at a point in time. The catalog
  cache is in memory only.
- Engine rows carry `pdbImportKey`: on the anonymized fixture 1469 of
  1564 rows hold the import counter's value and 95 hold 0. So it says
  "this row came from a player import", nothing more. libdjinterop's
  `create_track` writes 0. `originDatabaseUuid` and `originTrackId` are
  the library's own. `dateAdded` and `lastEditTime` are clocks, and this
  project lets no clock decide a sync (the `SyncPlan` comment in
  `sync_planning.hpp`).
- The rekordbox side has the pdb header sequence, which moves on every
  export and on every Seabass pdb write: a cheap "something moved"
  trigger, useless for "what". Row `date_added` is the collection add
  date. ANLZ mtimes are FAT clocks that Seabass's own writes touch too.
- The counter is no longer a content signal either. Since 2026-10-02
  every Seabass save with both catalogs levels it
  (`src/gui/edit/save_loop.cpp`, `keepImportLevel` and
  `settleImportLevel`, called at lines 253 and 268), so after any save the
  badge goes quiet while Engine has not caught up with a single track.

So a recorded base is required. **Decision: Seabass records a rekordbox
baseline at every point where it knows the two sides are level, and
plans by a per-item three-way merge of baseline, rekordbox now and
Engine now.**

### The three-way rule

For every item (a track's presence, a playlist's existence and name, a
membership, a rating, a comment, each cue), with B the baseline, R the
rekordbox side now and E the Engine side now:

| case | meaning | proposal |
|---|---|---|
| R equals E | level | nothing |
| B equals E, R differs | rekordbox changed it | apply to Engine, checked |
| B equals E, R lacks it, and B says Seabass put it there | the export regenerated the file and dropped what Seabass had written | restore onto rekordbox, checked |
| B equals R, E differs | Engine changed it (deck, Engine DJ) | listed as "Engine's own, kept"; cues stay Sync Cue Points' business |
| B, R and E all differ | both changed | conflict, unchecked, reason given |
| no B for this item | first use, or a stick never saved since this shipped | the fallback below |

The base only has to be right per item: any earlier rekordbox state is a
valid base for an item where it equals one side. That is what makes it
robust, and it is why a full stick backup's `export.pdb` can serve as an
emergency base later (not in v1).

### Provenance of cues and ratings on the rekordbox side

The restore case needs to know that a cue or rating on the rekordbox
side was written by Seabass (synced from Engine, or added in Seabass's
cue editor), not exported by rekordbox. Each baseline cue and rating
carries an origin: rekordbox, Seabass, or unknown. Seabass learns the
Seabass origin from its own writes:

- in this page's own save, exactly;
- in every other save that writes rekordbox or OneLibrary cues or
  ratings (`SyncPlanChange` towards rekordbox or OneLibrary,
  `RestoreMetadataChange` towards rekordbox, `AddCueChange` on
  rekordbox), through one new optional virtual on `PendingChange`
  (`rekordboxWrites()`, step 9 below), gathered by the save loop.

### Where the baseline lives

On the stick: `<stick>/Seabass/rekordbox-baseline.tsv.gz`, a new
`paths::stickRekordboxBaseline(stickRoot)` beside `stickMetadataCache`
(`src/infrastructure/paths/seabass_paths.hpp`). Not in the caches
directory, which is documented as safe to delete. On the stick rather
than on the computer because:

1. Undo. The file is a backup target of the save, so Undo Last Save
   rolls the baseline back with the catalogs. A file on the computer
   would silently disagree after an undo.
2. Restore and Clone carry it with the library it describes.
3. Two computers keep one truth.
4. `SaveContext` knows the stick root, not the library id.

A mirror under `localMetadataDir()` can follow if wanted; v1 does not
need it.

Beside it, `<stick>/Seabass/rekordbox-baseline-more.tsv.gz`
(`paths::stickRekordboxBaselineMore`, #368): the record's companion for
facts format version 1 has no room for (the genre first), so the record
stays version 1, which Seabass 1.0 reads. Its header carries the record's
`#sha256` value; its bound lines count only beside that very record, so a
record 1.0 rewrote or put back leaves them "not recorded". Everything that
treats the record specially treats the companion the same: it is backed
up and undone with it. rekordbox's My Tags (#369) are free lines in it,
which an older Seabass's record does not outdate
(`recorded_my_tags.hpp`). Grammar and rules in
`src/infrastructure/local/rekordbox_baseline_more_file.hpp`.

Format: TSV, deflated with the existing zlib compressor, escaping and
the closing `#sha256` line as in `BackupManifest`
(`src/application/backup_manifest.hpp`):

```
seabass-rekordbox-baseline <TAB> 1 <TAB> pdbSequence <TAB> engineInformationUuid <TAB> recordedAtUnix <TAB> writer
p  pdbPlaylistId  parentId  isFolder  path("Folder/List")
t  pathKey  stickRelativePath  pdbTrackId  analysisFile  rating|-  ratingOrigin(r|s|?)  comment  bpm  durationMs
c  kind  pad  posMs  isLoop  endMs  color  origin(r|s|?)        (the cues of the preceding t)
m  pdbPlaylistId  position  pathKey                           (ordered membership)
x  itemKey  rStateHash                                        (left out by the user)
#sha256  <hex>
```

`pathKey` is `application::normalizedPathKey` of the stick-relative
path, the same signal `matchTracks` treats as decisive within one stick.
Playlist ids come from `rekordboxPlaylistIdsByPath`
(`kaitai_rekordbox_reader.hpp`): they detect renames (same id, new path)
and include empty playlists, which `Track::playlists` cannot.

Size: measured on the anonymized fixture (1564 tracks, 2074 playlist
entries, 33 playlists) 379 KB raw, 34 KB deflated; placeholder text
compresses unrealistically well, so expect 0.5 to 0.8 MB raw and 100 to
250 KB deflated on a real stick. Negligible on a 97 percent full stick;
parsing is milliseconds.

### When the baseline is written

Per item, never wholesale:

1. **This page's save.** Every item applied or already level advances to
   R now. Everything else keeps its old B so it comes back next time:
   unticked rows and unresolved conflicts are offered again. Only an
   item the user left out ("Leave Out") gets an `x` line, so neither the
   page nor the badge brings it up until rekordbox changes that item
   again. The pdb sequence is re-read after the commit, because a
   restore may have written `export.pdb`.
2. **Any other save that wrote the rekordbox or OneLibrary side while
   the baseline was current** (its sequence equal to the pdb sequence
   read at save start): the touched tracks are refreshed from a Tracks
   stage read of `export.pdb` (about 0.1 s) and the ANLZ files the save
   backed up, the written cues and ratings are marked Seabass origin,
   and the sequence advances to the post-save value. If the baseline was
   not current (rekordbox exported in between), only the origin ledger
   is merged in and the base does not advance, since advancing it would
   hide the export's changes.
3. **Never on a read path.** Seabass reads do not write to the stick.

### The fallback without a baseline

First use, or a stick never saved since this shipped:

- Track in R, not in E, file present, not streaming: add to Engine,
  checked. Reason: no earlier record of this stick; rekordbox lists it
  and Engine does not. Additive and undoable.
- Track in E, not in R: `pdbImportKey` not 0 means the player imported
  it from rekordbox and rekordbox no longer lists it, and nothing
  records whether it was removed there: conflict. `pdbImportKey` 0 is
  Engine's own: listed, kept.
- Playlist in R only: create, checked. Playlist in E only: Engine's own,
  kept.
- Membership: rekordbox-to-Engine additions checked; Engine-only
  members a conflict, since removing them is destructive. Where the
  members both hold sit in another order, Engine takes rekordbox's,
  checked (the 2026-10-10 decision under "Membership" below).
- Ratings and comments that differ: conflict.
- Cues: exactly what `SyncPlanner::plan` decides today, so the fallback
  is Sync Cue Points' behaviour.

**Decision:** additive, unattributed items are checked; destructive ones
are conflicts. Reading "unsure means conflict" strictly would make every
addition a conflict on first use, which turns the page into a wall of
questions on the one run where it is most useful. Sebastian may want the
strict reading; it is one flag per section.

**Decision (review of step 2, 2026-10-09):** in the fallback, an empty
rekordbox value against a value Engine has (no comment while Engine has
one, unrated while Engine is rated) is Engine's own, kept, not a
conflict: removing a value is destructive and unattributed, so the first
run must not offer it. Two differing non-empty values stay a conflict.

**Decision (#570, 2026-12-29):** a conflict left unanswered on a
baseline-less run is asked again. A save settles only what was ticked or
answered; everything else is offered again, the order of a playlist too.
This replaces the decision of the review of step 10 (2026-10-09), which
recorded an unanswered conflict as the rekordbox side stands, so that the
next run read it as Engine's own and did not ask: a page that repeats a
thousand unanswerable questions seemed worse than one that says once that
undecided items count as Engine's own. In 2.0 the tick itself stages the
row and nothing is ticked at the start, so a save of one ticked row would
have settled the whole stick with it. The thousand questions have one
answer now, "Keep Engine DJ's for the rest (N)", which leaves the answers
already given alone. Seabass 1.0 keeps the old rule and says so on its
page.

**Decision (#570, 2026-12-29):** unticked is "not now", never "no". The
"no" is a button of its own on the row, "Leave Out": it unticks the row,
is staged and saved like a tick, goes back with Undo Last Save, and holds
until rekordbox changes the item. The page counts what is left out in one
line above the list, and "Show Them" lists it again, each row with "Offer
Again". An order offered again is marked left open, or it would read as
Engine's own. A question has no "Leave Out": Engine's side is its answer.
Nor has the move of a cue with its beat grid, nor the delete of a playlist
whose id rekordbox gave to another one.

The notes of deleted tracks, unreadable (`DeletionsUnread`), are settled
only by a save in which every such track is ticked or left out, and those
left out are noted. With one undecided the page asks again.

The record says what was left open with one more kind of declined entry,
`open:<itemKey>` with the text `asked`, for what it could not tell apart
from Engine's own change otherwise: a track, a playlist entry or a
playlist only Engine has, an order, and a rating or comment that differs.
The planner treats such an item as on a stick without a record. The mark
goes once the item is answered or declined, or once both libraries agree
(`settleLeftOpen`, `EngineUpdateProposal::leftOpenSettled`). Seabass 1.0
reads the entry as any other declined entry, never takes it for a decline
and drops it at its next Sync, which then follows 1.0's rule.

An order that differs in a playlist the DJ says was renamed is marked so
too: the answer settles the name, and the order is offered afterwards,
unticked, until it is ticked, left out or the same on both sides.

**Decision:** rows Seabass creates keep `pdbImportKey` 0. Stamping the
pdb sequence would make them look like player imports, which is a lie
with unmeasured player semantics; the baseline is the provenance.

## The page

Name: **Sync after Rekordbox Export**. Card in the Sync group beside Sync
Cue Points, subtitle "Bring the Engine library in line with the latest
changes after a Rekordbox export", shown when the stick has both
catalogs and is writable, read-only and lock handling copied from the
Sync Cue Points card. It was behind `experimentalFeaturesEnabled` at
first; the gate was lifted on 2026-10-10, after the Prime 4 played the
rows the feature wrote.

The page is a proposal first, then one save, as Sync Cue Points is: an
intro line saying what it was compared against ("Compared with how this
stick looked when Seabass last saved it, export 15132" or, on the first
run, a few sentences saying what and to what: "No earlier record of this
stick. What rekordbox has and Engine lacks is taken as added in rekordbox
and is offered; what Engine has and rekordbox lacks is left for you to
decide. Anything you leave undecided stays as it is and is asked again
next time."; one text for the page and the CLI,
application::engineUpdateIntroText),
then sections, each with a section-wide checkbox and one per row, each
row with its reason:

1. Conflicts, unchecked, with two buttons in the style of Sync's "use
   these cues", and in the section's header "Rekordbox's side for all",
   "Keep Engine's for the rest (N)" and "Clear all choices"
2. Playlists to create (parents first), rename, delete
3. Tracks to add to Engine, with cues, rating, comment and cover riding
   along
4. Tracks to remove from Engine (how many playlists hold each)
5. Playlist membership, added and removed, in rekordbox's order
6. Ratings and comments to Engine
7. Cues to Engine
8. Cues and ratings back onto rekordbox (the restores), their own
   section, so the user sees what the export had dropped
9. Engine's own, kept: shown, never written
10. Not added: the adds refused because the file is not on the stick

**Decision (first look, 2026-10-09):** conflicts come first, since they
are the only rows that need an answer. Under the intro a
legend says what the three direction chips mean, and the intro and the
legend fold away while the list scrolls (ScrollCollapse, as Clean Up
Duplicates). A row opens on a click to say exactly what the save does
with it, one line each, from the row's own payload (the model's
`details` role). The counts read "selected".

**Decision (#570, 2026-12-29):** nothing is ticked when the page opens,
and a tick is the staging, as on the other pages (#548). Leaving the page
as it opened asks nothing. After every choice the controller stages the
whole selection anew, once per turn of the event loop however many rows
moved, with the record last; a choice the session refuses (a save runs,
another page's edits wait, the last save was cut off) moves no row and
says why. "Sync Engine" writes what is counted. The rest is offered
again: a save settles only what was ticked, answered or left out.

"All the safe ones (N)" ticks what the planner offers. It leaves to a
tick of its own whatever takes something out of Engine (a track, a
playlist, a place in one, a cue from a pad, the cue point, a rating,
comment or genre emptied; by what the row writes, not by its reason), a
playlist's order, what waits on an open
question, and what "all" leaves out anyway (changed since it was chosen,
known to be deleted, left out). A sentence on the page counts the removals
and orders. `needsOwnTick()` in the list model is the one place that
decides it for each kind of row, and `tickedAtOpening()` the one place
for what is ticked at opening. "Select None" puts the page back as it
opened.

A tick brings what the row cannot be written without. Of the rows nobody
has decided, a new playlist brings what is in it, and a new track its
places in playlists Engine has, but no new playlist. What a cancelled or
failed save did not reach stays ticked and staged. Copying switched on in
Preferences after a tick is staged as the save starts.

Save label "Sync Engine". After the save the badge is gone, because the
save loop levels the counter and the baseline is recorded.

**Decision (#97, 2026-11-19):** when the libraries match the page offers
no stage and no save. With a baseline it says the stick is in sync.
Without one it offers "Remember this export", which records the baseline
through the session's save at once (`rememberExport()`: staged alone and
saved, backed up as every save is), so the first visit never asks for an
empty stage and a Save reading "(1)". Where the libraries differ, a first
record comes with the first choice, never on its own (#570). A save that landed whole is the confirmation toast, as on
the other editing pages; a save of the record alone counts no unit, so
the controller says what it recorded (`recordSaved`).

The badge: `DetectedStickListModel` gains an `engineUpdate` role with
the values `""`, `"cues"` and `"library"`, computed by an `AsyncRequest`
per mounted stick with both catalogs in `MediaController` (started in
`detect()` and `refreshSyncNeeded()`, the latter already called after
every save), never in `data()`, which today runs a file read per call
for `SyncNeededRole` (`media_controller.cpp:128`). With a baseline the
work is an in-memory diff of the Tracks stage the backup advisor already
reads on insert against the baseline's paths, playlists and ratings.
Without one, R against E at the Tracks stage, and the old counter test
for cues. No new disk read on insert. `StickHeaderRow.qml`'s badge reads
"Engine needs syncing" for `"library"` and leads here, "Sync Needed" for
`"cues"` and leads to Sync Cue Points as today.

**Decision (step 12, 2026-10-09):** the summary is
`application::summarizeEngineUpdate`. A baseline whose sequence equals
the pdb's is answered `""` from the two headers alone, with no catalog
read; only a stale one is read in full. Items declined at rekordbox's
present state do not raise the badge, as the page leaves them out.
Playlists come from the Tracks stage memberships, so an empty playlist
rekordbox made, renamed or deleted, and a comment, do not raise it; the
page shows them. The fallback compares by pathKey and playlist path
only: a file the stick lacks still reads `"library"` (the page then
shows it as a refusal).

**Superseded (2026-12-21):** the record-only diff disagreed with the
page whenever rekordbox moved away from the record and Engine already
had the change (an edit Seabass wrote to both, a player import), or the
record held a track neither library lists: the badge read "Engine needs
syncing" and the page found nothing. The badge now runs the page's own
plan (`EngineUpdatePlanner::plan` over the Tracks stage of both
catalogs, with `readEngineUpdateStickFacts`) and says `"library"` when
`engineUpdateTouchesLibrary` finds an edit or an answerable conflict
that is not a cue's. Engine's own items, refusals and suppressed keys
do not count. The current-record shortcut is unchanged.

A record older than export.pdb with nothing for the library shows no
badge (2026-12-24, #451): it is Seabass's own bookkeeping, and the page
had nothing for the user to settle. The page says where only cues
differ, cues Engine alone has among them, and links to Sync Cue Points.
The record catches up by itself, with the next save on the stick
whichever it is: when the plan then has nothing for the library, the
record takes the export as it is, and the cue, grid and waveform items,
the refusals and every recorded cue stay as they were, so they are asked
again. Nothing is written for it on plugging in or opening a page.
Remember this export is offered only where there is no record yet
(`canRememberExport`). `"cues"`
is now only the no-record counter test. The badge's Tracks stage pairs
by cached durations, so in rare cases its pairing can differ from the
page's Full one.

**What a save of Seabass's own leaves in the record (2026-12-24, #457):**
after every save, one into Engine alone too, the record moves on item by
item to what rekordbox and Engine now both have: a playlist's place and
name, each member, the order, a track, its rating, its comment
(`domain::adoptAgreed`). Who changed it, and in how many saves, does not
matter: with both alike nothing is left to sync, and a later change on the
player is a new one. Whatever is not clearly the same in both stays as the
record had it and is offered: changed in one library, two playlists at
Engine's path, two Engine rows of one file. A track new to the record goes
in once its rating and comment need no answer: alike in both, or
rekordbox has none and Engine's is its own
(`domain::ratingAndCommentSettled`). Before this, only the sequence
moved, and the next sync took Seabass's own delete for rekordbox's and
undid what the player had done since. The save loop reads export.pdb
before its first write and after its commit; when either read fails the
save counts and the record stays whole as it was, its sequence too. The
sequence moves on when a sync would touch nothing (#451), whatever items
are still open. A sync from the page keeps what it refused out of the
record in the same way: the members and order of a refused playlist, and
the rating, comment and cues of a file Engine has twice.

Known limit: a change that cannot be synced yet does not hold the
sequence back, so the badge is quiet: there is nothing a sync could do.
That goes for two Engine playlists at one path, another title there, two
Engine rows of one file, a file not on the stick, a folder where a
playlist should be, a delete held up by what is inside, and a tracks
folder that cannot be told. The record keeps the item open, and the page
offers it once the obstacle is gone; the badge says so only after
rekordbox's next export.

## Domain

New `src/domain/rekordbox_baseline.{hpp,cpp}` (types, `baselineFrom`,
no I/O) and `src/domain/engine_update_planning.{hpp,cpp}`, both in
`seabass_core` and `seabass_core_testing`.

Types, in outline:

```cpp
enum class ValueOrigin { Rekordbox, Seabass, Unknown };
struct BaselineCue { CuePoint cue; ValueOrigin origin; };
struct BaselineTrack { std::string pathKey, stickRelativePath, analysisFile; std::uint32_t pdbId;
                       std::optional<int> rating; ValueOrigin ratingOrigin; std::string comment;
                       double bpm; std::int64_t durationMs; std::vector<BaselineCue> cues; };
struct BaselinePlaylist { std::uint32_t id, parentId; bool folder; std::string path;
                          std::vector<std::string> members; };   // ordered pathKeys
struct RekordboxBaseline { std::uint64_t pdbSequence; std::string engineUuid; std::int64_t recordedAtUnix;
                           std::vector<BaselineTrack> tracks; std::vector<BaselinePlaylist> playlists;
                           std::map<std::string, std::string> declined; };

struct EngineUpdateItemHeader { std::string key; bool checkedByDefault; bool conflict;
                                EngineUpdateReason reason; std::string reasonText;
                                std::vector<std::string> dependsOn; };
struct TrackToAdd, TrackToRemove, PlaylistCreate, PlaylistRename, PlaylistDelete,
       MembershipEdit (adds with an "after" anchor, removes), MetadataEdit (toward Engine or rekordbox),
       CueEdit (a SyncPlan, either direction), EngineUpdateConflict (the two candidate payloads);
struct EngineUpdateProposal { ...one vector per section...; std::vector<Track> engineOwnKept;
                              bool empty() const; bool onlyCues() const; };
class EngineUpdatePlanner { static EngineUpdateProposal plan(const EngineUpdateInput &); };
```

What it reuses, and what it must not:

- Pairing: `matchTracks(rekordbox, engine, MatchScope::OneStick)`
  (`track_matching.hpp`), then keyed by `normalizedPathKey` of the
  stick-relative path. Engine rows with `streamingSource` are dropped,
  the Sync convention. Two Engine rows for one file: conflict, "Clean Up
  first". A rekordbox file missing on disk: no add, said so; never
  transliterate a path (`docs/write-path-rules.md`).
- Playlists: diff by pdb id between B and R for create, delete and
  rename. rekordbox gives a deleted playlist's id to the next item it
  makes (#99), so an id under a new path is planned as B's item deleted
  and R's created only when that is certain and safe: two playlists
  that both hold tracks and share none, or a playlist and a folder; the
  delete a plain row (Engine has exactly one item at the old path, of
  the same kind, a playlist there holding exactly B's tracks, each one
  Engine row, a folder nothing at all); the create at a path whose
  parent Engine already has, every track of a new playlist with a row.
  Everywhere else the id pairs as before: a rename where the members say
  it is the same playlist, or the conflict that raises. Two folders pair
  by id.
  **Decision (#125, 2026-11-24):** a playlist under a renamed id is that
  playlist renamed only where rekordbox's list keeps at least half of
  the recorded one's tracks (a track the record declines as a member of
  the id counts as one of them), or the recorded list is empty (a
  rename then takes nothing out of Engine). Where it keeps fewer (the
  House/Warmup case, a list sharing nothing whose delete is not plain,
  rekordbox's list emptied) a rename would take most of Engine's
  playlist out on a guess: one conflict under `playlist:<id>` names both
  readings and the DJ picks. rekordbox's side: the old playlist deleted
  and the new one created with its tracks (what the export shows), the
  delete under #99's `reused:` key so the page stages it directly before
  the create and a save that stops between them is recorded as #99's.
  Engine's side: Engine's playlist kept, renamed and given rekordbox's
  tracks (the id's reading). The question is raised only where the two
  answers write differently: Engine's copy exactly as recorded, entry
  for entry in its order (a track moved or doubled on the player is the
  DJ's edit too), every entry one the plan can place. The numbers in
  both texts are the decision's: the tracks the record holds and the
  ones it declines for the playlist. Otherwise (the DJ's edits on the player,
  a file with two Engine rows, a streaming track, a file not on the
  stick) a delete could lose what only Engine's copy holds, so both
  readings come to the same write and nothing is asked: a rename row of
  the usual kind, ticked as any rename, with rekordbox's changes as
  member rows, Engine's additions kept where they are and its removals
  left out as Engine's own (the member rule for any playlist). Its
  reason says what happens, names what stays and what Seabass cannot
  match, and says why it is not asked. A member of rekordbox's list no
  row can put into Engine stays out of the record under the id. Either
  answer leaves Engine holding
  rekordbox's list, so the record takes rekordbox's playlist under the
  id, exactly its tracks in its order: the answer's rows all carry the
  playlist's key, so the members and order are held only while the
  conflict is open (`heldWhileOpen`), and go with the answer once it is
  given; a save that stops before the answer lands puts them back.
  Unanswered, the record keeps the old playlist whole, and the conflict
  comes back.
  The line at one half is a judgement: below it a rename removes more
  of Engine's playlist than it keeps.
  Engine's reader gives an empty folder as a playlist holding nothing,
  so a recorded folder Engine has that way is a plain delete too.
  **Decision (#124, 2026-11-24):** an id that changed kind (a folder's
  given to a playlist, or the reverse) is never a rename. With nothing
  of the old item to delete (Engine has nothing at its path, or rekordbox
  has another item there), the new one is created like any other. Where
  Engine still has the old item and the pair is not plain, it is one
  refusal under `playlist:<id>` that says why and what to do (delete or
  rename Engine's copy in Engine DJ; save the rest and sync again when
  the new item's folder is made by the same plan; save with them ticked
  when what keeps a recorded folder is what rekordbox deleted from it or
  moved out of it, offered in the same plan). Where only the new item's
  folder stands in the way and no plain row makes it (Engine deleted it,
  or it waits on a conflict), a refusal would come back at every sync, so
  it is a conflict instead: rekordbox's side deletes the old item under
  its `reused:` key (an answer's row that keeps its own key, staged first
  as #99's) and creates the new one with its folder; Engine's side leaves
  Engine as it is, the record taking the new item. The record keeps the old item under the id
  whole, its members and their order with it (`keepPreviousItems` puts
  back the whole item where the record would hold the id as the other
  kind), so it comes back for the same reason until then. Nothing inside
  a refused new folder is planned to be written: each item in it is a
  refusal of its own, so no save makes the folder through a child. A
  recorded playlist rekordbox moved into such a folder stays whole in
  the record while refused, its members and their order with them (the
  plan lists them as held, `declinedSuppressed`), and Engine's copy is
  accounted for by its refusal, not listed as Engine's own.
  **Decision (#126, 2026-11-24):** the check also runs where rekordbox's
  new path pairs first, with Engine's playlist already at that path or
  with the group of rekordbox playlists spelling it: when the two are
  certainly two items and the old one's delete is plain, the old one is
  offered for deletion under its `reused:` key. No create goes with it
  (Engine has the path, or the group's conflict makes it), so the delete
  is staged with the other deletes. Engine's playlist at the new path is
  paired as one the record does not know: what only it holds is a
  conflict, as for any playlist without a record. A save that stops
  before that late delete records the old playlist whole under the id,
  and none of the new one's tracks that landed before it, so the next
  analysis offers the delete again. Staged late, such a delete is #112's
  case below, and finds the playlist the same way.
  **Decision (#112, 2026-11-24):** a delete does not depend on the
  renames above it: the playlist goes whatever name its folder has, so
  it ticks apart from them, and the page never holds it back for one.
  Deletes are staged after the renames (a folder's delete waits for what
  rekordbox moved out of it), so the planner's path assumed every rename
  of the plan: under a folder rename left unticked it named a path Engine
  did not have, the delete found nothing, was skipped, and the skip
  counted as done (the record dropped the playlist, Engine kept it). The
  delete now carries Engine's path before the save (`pathNow`), and the
  page stages it at that path with only the renames staged before it
  applied (`pathAfterRenames`), so it is made where Engine has it then.
  Holding it while it waits on the unticked rename, as #128 holds a row
  on an open conflict, was the other way: it would turn a ticked delete
  into one not made for a dependency the delete does not have, and come
  back at every sync while the rename stays out. The row still shows the
  path after every rename of the plan, as the plan reads with all ticked.
  **Decision (#137, 2026-11-24):** Engine's delete of a folder takes
  everything below it, so a delete never goes while Engine has something
  below it the save does not take out first. The delete depends on the
  rows that do: the deletes of what rekordbox deleted inside it and the
  moves of what rekordbox moved out of it (each with what that row
  needs). Unticking one takes the folder's delete with it, neither
  applied nor declined, so the record keeps the folder. At the next sync
  a declined move keeps the delete out with it, shown as a row held back
  under the delete's key, no tick, that names the move it waits on (the
  record keeps the folder, as for any refusal); a row waiting on a
  conflict holds it (#128). A move counts only as a row of the item's own
  (a rename, or a conflict under its key): an item rekordbox put where it
  spells the path twice, or where Engine spells it twice or already has
  it, is moved by no row. Anything below it that no row takes out (a
  playlist made on the player, an item rekordbox moved out that no row
  moves) makes the delete a refusal under its key that names it and says
  to delete or move it in Engine DJ first. At save time the delete checks
  Engine's write root: anything still below the path fails the save (it
  goes back whole), naming it, rather than go with the folder.
  **Decision (#99, 2026-11-21):** the delete and the create are two
  items, ticked apart. The create is `playlist:<id>` as always; the
  delete has a key of the plan's own, `reused:<id>:<old path>`, outside
  the item grammar and never written to the record (no new key form on
  disk: a 1.0.1 record reads, and a 1.0.1 reads ours). rekordbox no
  longer has the old item, so the next record holds no entry for it
  whatever the save did: the id holds R's playlist (or nothing, the
  create left out or declined), and nothing of the old playlist's
  tracks can land under the new one. Its tracks get no rows of their
  own; the delete takes them, as any delete does. Declines the record
  holds under the id (`playlist:`, `member:`, `order:`) were made about
  the old playlist: they suppress nothing of the new item and are not
  carried into the next record. A track the record declines as a member
  of the old id counts as one of its tracks for "share none": rekordbox's
  old playlist held it, so the two are not certainly unrelated, and the
  id pairs as before (a rename).

  The trade-off, plainly: left unticked, the delete means "leave
  Engine's playlist alone". The old playlist becomes Engine's own for
  good: it is listed as Engine's own and is not offered for deletion
  again. It is never adopted into the new playlist under the id; but a
  playlist rekordbox later makes at the old path again is paired with
  it by path, like any rekordbox playlist without a record: rekordbox's
  tracks are added, ticked, and each track only Engine's copy holds is a
  conflict ("no earlier record says which side changed it"). Nothing is
  written over without asking.

  The known reading: a real rename in rekordbox that also replaced every
  track cannot be told from a deleted playlist whose id went to a new
  one, and is read as delete plus create. Applied, Engine's playlist
  loses its identity (it is a new playlist) and its place among its
  siblings, which the created playlist does not inherit. Accepted.

  The record is built with `previous` read without the old playlist
  (`keepPreviousItems` takes the reused key for that, at stage time and
  again after the commit).

  The order, delete first: when both are ticked, the page stages the old
  playlist's delete before the new one's create (the plan's usual order
  puts every create before every delete): every such delete first,
  before any create or rename of the save. The record can
  hold only one item under the id, so a save that stopped with the new
  playlist made and the old one still on Engine would leave a state no
  record describes; delete first, that state cannot arise. Nothing else
  needs the usual order for this pair: the reuse rule makes sure the
  paths differ, rekordbox has nothing at the old path, Engine has
  exactly one item there (and, for a folder, nothing inside it), and the
  new playlist's parent exists. Staged before this save's renames, the
  delete names the old playlist where Engine has it then, the path the
  reused key records. (A create inside a folder renamed in the same
  export has that rename staged before it, #127. The deletes of reused
  ids are staged before the first create, so a rename pulled ahead by
  any create still comes after every one of them.) A save the DJ
  cancels leaves one of three states,
  each one the record says (a save that fails goes back whole):
  - neither half landed: the record keeps the old playlist whole, with
    exactly its own declines under the id, and the next analysis offers
    both again. What the DJ left out of the new playlist in that save (a
    member, the create) cannot be recorded under the
    id while it holds the old playlist: they are forgotten and asked
    again;
  - the delete landed, the create did not: the record holds nothing
    under the id, and the next analysis offers the create like that of
    any new rekordbox playlist, its tracks' adds ticked, nothing in
    conflict. A member the DJ left out stays declined: the decline was
    made about this same new playlist, the only item left under the id;
  - both landed: as for a save that finished.
  Left unticked, the delete is the DJ's choice: the create may land
  alone, and the old playlist is Engine's own from then on, as above.

  A crash after Engine's commit and before the record is written leaves
  the record holding the old playlist under the id; the save's note of
  being in progress is still on the stick, so the next session offers
  Undo Last Save, which puts back m.db and the record together. Without
  the Undo: if both halves had landed, the next analysis proposes nothing
  for the pair but the member adds the DJ had not ticked, offered again;
  if only the delete had landed, it raises the general conflict
  "rekordbox renamed this playlist to ... and Engine no longer has ...",
  and choosing the create there can bring "Engine took this track out"
  rows at the sync after it.

  **Decision (#128, 2026-11-24):** a row that depends on a conflict's
  key waits for its answer. The page holds it back, unticked, while the
  conflict is open, and it cannot be ticked then; an answer that writes
  something gives it its default tick, taking that answer back or one
  that writes nothing leaves it out. So a new playlist inside a renamed
  folder Engine no longer has is not made (with the folder) when the DJ
  answers "Leave Engine without it". Left out that way it is neither
  applied nor declined, so it comes back; and a create inside a folder
  Engine does not have and no plain row makes (Engine deleted it, or it
  was left out) is a conflict of its own, "creating it makes the folder
  too", never a ticked create that brings the folder back. A conflict
  answered while one it depends on is still open says so ("waits", and
  which answer it waits for), not answered with nothing written; its
  answer's rows are ticked once that answer is given. Switching an
  answer, or taking it back and answering again, keeps out the rows the
  DJ unticked while the earlier answer stood. A recorded playlist
  rekordbox moved into a folder Engine deleted since the record is a
  conflict too, never a ticked rename (Engine refuses a move into a
  folder it does not have, and the save would fail whole): rekordbox's
  side makes the folder again and moves it in, Engine's leaves it where
  it is; its members wait as recorded until it has moved. This comes
  before #125's question for a reused id: whichever reading, Engine
  cannot hold the playlist at its new path until the folder exists
  again. A folder two answers make in one save is made once.

  Without a baseline a rename is guessed only when parent and members
  agree closely, and the guess is a conflict. An Engine path
  that resolves to more than one playlist
  (`enginePlaylistCountAtPath() != 1`, `engine_playlists.hpp`) is a
  conflict, the rule Browse already enforces. **Decision (review of
  step 13, 2026-10-09):** rekordbox playlists sharing one path are one
  group, since Engine holds one per path (UNIQUE(title, parentListId)).
  The member the baseline knew at that path is paired as usual; the
  rest, all of it without a baseline, and any rename onto a sibling's
  path, is one conflict keyed by its lowest pdb id: create (or fill)
  one Engine playlist with the union, first list first, or leave the
  path alone. Folders, holding no members, merge into one. The pdb
  reader now gives each membership its playlist id, so the lists stay
  apart (`engine_update_planning.hpp`).
- Membership: a three-way merge of the ordered member lists.
  `alignTo()` in `playlist_sync.hpp` is not enough: it counts only
  tracks every library lists and ignores order, and new tracks must be
  members too. Each add carries the preceding member in R that E holds
  or that is being added, so order survives. `sameSong()` handles the
  copy-swap case.

  **Decision (2026-10-10): order is rekordbox's to decide; never a
  conflict.** Sebastian, on WS_NEW's four order conflicts (both sides
  held the same tracks, one block at the top in rekordbox and at the
  bottom in Engine, the rest in the same order): "Then those 4 are not
  conflicts." rekordbox is the source for playlists in his workflow. The
  order of the members both sides hold is merged three-way only where
  the record attributes the change: rekordbox alone changed it, each
  move is its own checked item ("rekordbox moved this track within
  "P""); Engine alone changed it, Engine's own, kept, under
  `order:<playlistId>`. Every other case (no record of the playlist, a
  record that lacks the members out of place, both sides changed it)
  gives Engine rekordbox's order, checked, as membership moves (each a
  remove and an add, after the member before it), every move under the
  one item `order:<playlistId>`, so they tick together and a decline
  stays out while rekordbox's order is the one declined. The reason says
  what differs: when the members that move (those outside the longest
  common order) are one run on both sides, where that run sits, counted
  over the whole playlist, "29 tracks sit at the top in rekordbox and at
  the bottom in Engine; Engine takes rekordbox's order", "2 tracks sit
  at positions 6 to 7 in rekordbox and at the top in Engine; ..."; any
  other difference "The two orders differ (2 tracks move); Engine takes
  rekordbox's order". The reason code stays `NoBaselineOrder` without an
  attributing record and `BothChanged` when both changed it. An order
  left open without an attributing record is offered again (#570). This
  replaces the per-playlist order conflict of 9f5a6902 (one conflict
  keyed `order:<playlistId>`, rekordbox's order or Engine's).
- Metadata: rating and comment in v1. Title, artist and album are v2
  (libdjinterop `set_title`). Key stays out: `set_key` rewrites
  `trackData`, which would create an analysis blob (case j3 in
  `docs/engine-import-prompt.md`).
- Cues to Engine: R's delta against B (added, moved outside tolerance,
  removed), applied onto E's set with `cueToleranceFor(R.bpm, E.bpm)`
  (`cue_tolerance.hpp`), translated with `translateCuesForEngine` and
  compared through `cuesFromEngine` (`engine_cue_translation.hpp`),
  emitted as a `SyncPlan` with `keepExistingColours` so `SyncPlanChange`
  writes it unchanged. A pad whose E value equals neither B nor R is a
  conflict, phrased by `describePadDifference`. Junk cues excluded via
  `isJunkCue` and `MatchingPolicy::ignoreCuesAtStart()`. The pad-at-a-
  memory-cue case is `cuesFromEngine`'s uncertain list within half a
  beat (`SyncPlan::Reason::EngineMemoryOrHotCue`); there is no 500 ms
  rule in the code and none is invented.
- Cues back to rekordbox: B holds cue c with Seabass origin, R lacks it,
  E holds it (via `cuesFromEngine`): a `SyncPlan` toward rekordbox with
  R's cues plus c, reason "rekordbox's export dropped 2 cues Seabass had
  synced from Engine; they go back". Rekordbox origin: the DJ deleted it
  in rekordbox, so remove it from Engine, checked. Unknown: conflict.
  Ratings the same way.

  **Decision (2026-10-10):** an empty rekordbox pad never beats an
  Engine cue (Sebastian: "if rb has no cue and engine 1, and rb was
  synched, engine wins!"). Where rekordbox holds nothing of a kind on a
  pad (no hot cue, or no hot loop, or nothing at all; a junk cue counts
  as nothing) and Engine holds one there, with everything rekordbox
  holds on the pad also on Engine's, Engine's goes onto rekordbox: a
  checked `CueEdit` in `cuesToRekordbox`, reason
  `EngineUpdateReason::EngineOverEmptyPad`, "rekordbox has nothing on
  pad 1; Engine's cue at 0:30.251 goes back", whatever the baseline
  says. A pad Engine set after the record is no longer Engine's own,
  kept, and an unknown-origin pad rekordbox lacks is no longer a
  conflict. One exception stays: B records a cue on the pad as
  rekordbox's own that R lacks, the DJ deleted it in rekordbox, and it
  comes off Engine (`RekordboxRemoved`). A Seabass-origin pad the
  export dropped whole keeps its restore wording (`ExportDropped`), the
  same write. Engine keeps eight hot cues and eight saved loops, so one
  Engine pad can be a cue and a loop at once where rekordbox's is one
  or the other: the WS_NEW rows "Pad 1: rekordbox no cue, Engine
  0:30.251; both sides changed it ... (recorded empty)" were a pad
  where rekordbox held the loop Engine holds and Engine a cue beside
  it, compared as one item that both sides had changed from the empty
  record. A loop on one side and a cue on the other, each alone on the
  pad, stays a conflict. Sync Cue Points decides the same
  (`SyncPlan::Reason::EngineOverEmptyPad`, a write onto rekordbox, not
  a `PadsDiffer` choice), and so does the fallback without a baseline:
  both planners call `engineCuesOverEmptyPads` (`junk_cue.hpp`), beside
  `startCuesOverEngine`. Memory cues are not pads and keep their rule.
- Reasons are short, positions via `formatCuePosition`, catalog names
  via `catalogDisplayName`, no dashes.

## Writers

All through the staged-edit machinery (`src/gui/edit`, `SaveContext`,
`PendingChange`, `runSaveLoop`, `docs/write-path-rules.md`).

**One owner for the page.** `LibraryEditSession` refuses a change whose
`owner()` differs from the session's editor
(`library_edit_session.cpp:288`). `SyncPlanChange` is owned by "sync",
`MarkRekordboxImportedChange` by "library-health". Add
`src/gui/edit/changes/owned_change.{hpp,cpp}`: wraps any `PendingChange`,
returns the wrapping owner, prefixes `id()`, forwards everything else.
Nothing `dynamic_cast`s changes today. The page's owner is
"rekordbox-export-sync". Side finding to test on its own:
`SyncController::markRekordboxImported()` stages a "library-health"
change into a session that may already hold "sync" changes, which this
rule should refuse; moot in practice since the save loop levels the
counter anyway.

**A new Engine row in an existing library.** `EngineLibraryCreator::create`
(`libdjinterop_engine_library_creator.cpp`) is whole-library only and
two of its helpers are unsafe on a library a player owns:
`markTracksForDeviceAnalysis` runs `UPDATE Track SET isAnalyzed = 0;`
with no WHERE (line 538), and `copyArtworkInto` gives up with
`remove_all(Artwork/)` (line 359). `applyCuesToSnapshot` assumes
44.1 kHz (`DefaultSampleRate`, line 56), 9 percent wrong for a 48 kHz
file. Reusable: the snapshot field mapping, the relative-path handling
with its Windows and UTF-8 cases, the `ensure()` folder walk,
`verifyInformationRowAtIdOne` as a post-write guard. New
`src/infrastructure/engine/engine_track_rows.{hpp,cpp}`:

```cpp
struct NewEngineTrack { domain::Track source; double sampleRateHz; std::string realEngineLibraryPath; };
struct EngineTrackCover { std::function<void(const std::string &)> beforeWrite; bool written; std::vector<std::string> filesWritten; std::string problem; };
std::string engineRelativePath(const std::string &trackFile, const std::string &realEngineLibraryPath);
std::int64_t createEngineTrack(const std::string &writeRoot, const NewEngineTrack &, EngineTrackCover *, std::string *error);
int markForDeviceAnalysis(const std::string &databaseFile, const std::vector<std::int64_t> &ids, std::string *error);  // per id
int removeEngineTrackRows(const std::string &databaseFile, const std::vector<std::int64_t> &ids, std::string *error);
```

(As delivered in step 6: the real library path rides on NewEngineTrack
because a save writes a scratch copy while the row's path is relative to
the stick; the cover's hook and outcome are a required out-parameter.
The cues are written at the file's rate through
`LibdjinteropEngineCueWriter::writeHotCuesAtSampleRate`. A new row has
no trackData until the player analyses it, so it records no rate, and
`LibdjinteropEngineReader` reads its cues at the 44.1 kHz guess: 9% late
for a 48 kHz file until then.)

Cues are written after creation by the shared
`LibdjinteropEngineCueWriter`, one Engine cue path. The sample rate
comes from `TrackMetadataProbe`, never a default. The cover goes through
`repairArtwork` (`engine_artwork.hpp`), which respects file versus
in-database storage and protects what it writes. `AddEngineTrackChange`
declares `m.db` as its backup target and refuses Engine 1.x. The
optional follow-up is switching the creator onto the extracted helpers.

**Removing an Engine row.** `removeEngineTracks` (`engine_playlists.cpp:260`)
calls libdjinterop's `remove_track`, a bare `DELETE FROM Track` without
foreign keys (`track_table.cpp:700`), so PerformanceData survives, and it
refuses tracks that are in a playlist. **That is a latent bug in
`DeleteTracksChange` today.** The right SQL exists in
`tools/engine_import_probe.cpp` (one transaction over PlaylistEntity,
PreparelistEntity, PerformanceData, ChangeLog where it is a table with a
trackId, then Track; Engine's trigger relinks the chains). Lift it into
`removeEngineTrackRows`, fix `removeEngineTracks` with it as a commit of
its own, with a red test showing the leftover rows. AlbumArt rows stay,
they are shared; audio files stay, they belong to rekordbox. Upstream
first for the libdjinterop side (`remove_track` leaving rows behind).

**Engine playlists.** Present: `addToEnginePlaylist`,
`removeFromEnginePlaylist` (append only), `deleteEnginePlaylist`,
`enginePlaylistExists`, `enginePlaylistCountAtPath`,
`engineTrackIdsForFile` (resolves a new row's id from its file at apply
time, which lets a membership change follow an add in the same save).
Add `createEnginePlaylist` (the `ensure()` walk),
`renameEnginePlaylist` (`set_name`, `set_parent`) and
`insertIntoEnginePlaylist` with an "after" anchor (`add_track_after`);
all exist in libdjinterop's `playlist.hpp`. `DeletePlaylistChange` is
reused through `OwnedChange`. `AlignPlaylistChange` only appends and
removes with no order and no new tracks, so `EngineMembershipChange`
is written on top of these instead.

**Metadata.** Engine: `LibdjinteropEngineCueWriter::writeAnnotation`.
rekordbox: a `domain::MetadataRestoreProposal` staged as
`RestoreMetadataChange` through `OwnedChange`; it already handles the
scratch session and the OneLibrary mirror. `export.pdb` has no room for
comments (1160 of 1161 rows have a zero span), so comments reach
OneLibrary only.

**Cues, both directions.** `SyncPlanChange` through `OwnedChange`. Cues
for new tracks go inside `AddEngineTrackChange`.

**The counter.** Nothing to stage: `runSaveLoop` levels it for every
save with both paths.

**Recording the baseline.** `RecordRekordboxBaselineChange(stickRoot,
next)`, staged last, declares the baseline file as a backup target and
registers a hook on a new `SaveContext::onAfterCommit`, run at the end
of `runSaveLoop` after `settleImportLevel`: re-read the pdb sequence,
drop entries whose change id is not among the applied ids, write with
`writeFileDurablyAtomic`. Storage in
`src/infrastructure/local/rekordbox_baseline_file.{hpp,cpp}` with a
required error out-parameter on the read ("safety-critical answers must
not be optional"), a header-only sequence read for the badge, and the
atomic write. The baseline file joins the upfront backups whenever it
exists, so Undo restores it.

**The origin ledger in other saves.** `virtual std::vector<RekordboxWrite>
rekordboxWrites() const` on `PendingChange`, implemented by
`SyncPlanChange` (target rekordbox or OneLibrary),
`RestoreMetadataChange` (rekordbox) and `AddCueChange` (rekordbox).
`runSaveLoop` gathers them for the applied ids and merges them into the
baseline as Seabass origin, advancing the sequence only when the
baseline was current at save start.

Staging order (the save applies in order): create playlists, add
tracks, renames, memberships, metadata, cues to Engine, playlist
deletes, track removals, restores to rekordbox, record baseline.

## GUI

- `src/gui/engine_update_controller.{hpp,cpp}` deriving from
  `StagedCueEditController` (scan request, session attach, staging, undo
  and status for free). `analyze(rekordboxPath, enginePath)` reads
  rekordbox, Engine and OneLibrary at `Detail::Full` through
  `LibraryCatalogCache` (the pattern in `sync_controller.cpp`), the
  rekordbox playlist ids, the Engine playlist list, a new raw-SQL
  `readEngineRowProvenance()` for `pdbImportKey` (kept out of
  `domain::Track`, like the analysis state), the baseline and the import
  state, then runs the planner. `setIncluded`, `setSectionIncluded`,
  each staging at once (`stageNow()`; `dependsOn` is honoured: unticking an
  add unticks its memberships), `resolveConflict(index, rekordboxSide)`.
- `src/gui/engine_update_list_model.{hpp,cpp}`: `QAbstractListModel`
  plus `StagedPlanModel`, modelled on `SyncPlanListModel`. Roles:
  section, kind, title, artist, detail, reason, isConflict, included,
  staged, stagedDescription, direction.
- `src/gui/qml/RekordboxExportSyncPage.qml` from `SyncPage.qml`:
  `EditSessionHost { feature: "rekordbox-export-sync"; saveLabel: "Sync
  Engine" }`, `BackBreadcrumb` through `editHost.requestLeave`, a
  `ListView` with `section.property`, `SeabassCheckBox` everywhere, a
  conflict delegate with the reason and two buttons, a link to Sync Cue
  Points when `onlyCues`.
- Routing: `Main.qml` component and handler next to `onSyncRequested`;
  `StickListPage.qml` signal and forwarding; `StickToolCards.qml` card
  in the Sync group; `StickHeaderRow.qml` badge as above.

## Tests

- `tests/engine_update_planning_test.cpp` (plain `assert`, pattern
  `sync_planning_test.cpp`): one case per row of the three-way table and
  per section; a Seabass-origin cue dropped by R gives a restore, a
  rekordbox-origin one gives an Engine removal, unknown gives a
  conflict; a rating restore; declined items persisting; the
  no-baseline fallback; streaming rows ignored; two Engine rows a
  conflict; idempotence (plan, apply in memory, plan again is empty); a
  48 kHz track.
- `tests/rekordbox_baseline_file_test.cpp`: round trip, escaping, sha
  mismatch refused, truncated file refused, header-only sequence read.
- Writer tests on copies of `tests/fixtures/anonymized_library`, never
  the fixture (copy first): `engine_track_rows_test` (a created row
  reads back through `LibdjinteropEngineReader`; `isAnalyzed` 0 and NULL
  blobs on that id only, the count of analysed rows unchanged; the
  Information row still single, not assumed at id 1; removal leaves no
  PerformanceData, PlaylistEntity or PreparelistEntity; the playlist
  chain intact), `engine_playlists_test` (create, rename, insert-after,
  delete), `add_engine_track_change_test` through `runSaveLoop` with
  undo restoring `m.db` and the baseline.
- `tests/engine_update_controller_test.cpp`, pattern
  `playlist_diff_controller_test`: the fixture copy is in "Sync Needed"
  state (pdb 15132, counter 14204) with no baseline; analyze, stage,
  save, re-analyze to empty, baseline present, undo.
- `tests/qml/tst_RekordboxExportSyncPage.qml` with
  `stickFixture.stickCopy`; `tst_StickHeaderRow` for the badge routing;
  `tst_StickToolCards` and `tst_PagesCompile` for the card and page.
- Every test red once without its part of the fix. Lints: no em dashes
  and no spaced double hyphen in string literals, `SeabassCheckBox`
  only, `IconToolButton` for icon-only buttons, `toLocalFileUrl`, no raw
  future reads, UTF-8 path helpers only, SPDX headers, `const` and `let`
  in QML.
- Rig: a check in `tools/rig-edits.sh` that plants a baseline lacking
  one track and removes that track's Engine row (the probe's SQL), drives
  the page, saves, asserts the proposal is empty, undoes, and asserts
  the catalogs are byte-identical to the baseline sha list; via
  `tools/rig_engine_update.cpp` with a `RIG RESULT:` line. Refuses the
  protected sticks.

## Hardware checks owed

1. **Rows Seabass added to a player-written library**, the highest risk:
   the Prime 4 once called a Seabass-created library corrupt and replaced
   `m.db` (2026-09-17). SHAKEDOWN8B: record with
   `engine-import-probe.sh`, sync in the GUI, eject, Prime 4 browses,
   loads and analyses the new track, cover shown, cues in place; record
   and verdict. Then the Go+.
2. **48 kHz cue basis.** On WHALESHARK2 read-only, whether player-imported
   unanalysed 48 kHz rows store quickCues at 44.1 or 48 kHz; then one
   Seabass-created 48 kHz row with a cue at 60 s checked on the deck.
   Decides the sample-rate rule; without it a re-plan after a save may
   propose phantom cue moves.
3. **Removed rows and new or renamed playlists** visible and ordered on
   the deck.
4. **What a rekordbox 7 re-export does to Seabass-written ANLZ cues and
   pdb ratings on unchanged tracks**: the premise of the restore
   section. One planted-cue export on SHAKEDOWN8B from neo, `rig_catalog`
   before and after.
5. **Restores read on a CDJ-3000X and an OMNIS-DUO** (OneLibrary mirror).
6. `seabass-cli sync-after-export --rekordbox P --engine E`: read-only
   proposal with `why:` lines, like `sync --dry-run`; after each
   hardware round the plan must be empty. Evidence under
   `project/evidence/rekordbox-export-sync-<date>/`.

## Order of work

One commit per step, each with the test that goes red without it.
Implementation by Opus 5.5 subagents, one step each, against this plan;
review in the main session.

1. Baseline types and `baselineFrom`, with `rekordbox_baseline_test`. 0.5 d
2. Planner: tracks, playlists, membership, metadata, with the planner
   test cases. 2 d
3. Planner: cues, three-way plus restore plus fallback via
   `SyncPlanner`, with the cue cases. 1.5 d
4. Baseline file I/O and `paths::stickRekordboxBaseline`, with the file
   test. 0.5 d
5. `removeEngineTrackRows`; fix `removeEngineTracks` and
   `DeleteTracksChange` (red test: PerformanceData left behind). 0.5 d
6. `engine_track_rows` create path extracted from the creator, with the
   per-id analysis test. 1.5 d
6b. The Engine reader takes the file's sample rate for rows that have
   no analysis yet. Found in step 6: a row waiting for the player's
   analysis has NULL `trackData`, so nothing in it records a rate, and
   `LibdjinteropEngineReader` assumes 44.1 kHz; the cues of a 48 kHz
   file then read 9 percent late until the player has analysed it. That
   is true of every player-imported unanalysed row on a real stick (the
   anonymized fixture has 1214 of them), not only of rows Seabass adds,
   and it would make the planner propose phantom cue moves right after
   a save. Fix: for a row with cues and no `trackData`, the reader asks
   `TrackMetadataProbe` for the file's rate, cached per stick in the
   existing metadata cache so a 1200-row stick is probed once, with the
   rows that have no cues left alone (nothing to convert). Red test: the
   step 6 case that pins the wrong value today goes green. Also fixes
   today's Sync Cue Points on such rows. 1 d
7. Engine playlist create, rename, insert-after, with tests. 1 d
8. `OwnedChange` and the Add, Remove, Playlist and Membership changes,
   with save-loop tests including undo. 2 d
9. `SaveContext::onAfterCommit`, `RecordRekordboxBaselineChange`, the
   `rekordboxWrites()` ledger, with tests. 1.5 d
10. Controller, list model, controller test. 2 d
11. Page, routing, card, QML tests. 2 d
12. `engineUpdate` role, badge rework, the cheap summary, with
    `tst_StickHeaderRow` and a cost test (no extra catalog read on
    insert). 1 d
13. CLI proposal, `rig_engine_update`, the rig check. 1 d
14. Hardware rounds 1 to 5 and the evidence README. 1 to 2 d with
    Sebastian

About 18 to 20 working days. Experimental until rounds 1 and 2 pass;
the gate was lifted on 2026-10-10, after the Prime 4 played the rows the
feature wrote.

## Risks

- New rows in a player's `m.db`. The creator's guards are reused per
  row, never library-wide; see the two unsafe helpers above.
- libdjinterop is a pinned submodule (fork `sebasje/libdjinterop`).
  `remove_track` leaves rows behind; `create_track` hard-codes
  `is_analyzed`. Fixes go upstream first, pins must be reachable.
- `export.pdb` capacity on the reverse direction: `appendPlaylistEntries`
  throws `PdbPageFull` (#62), so v1 restores only cues (ANLZ) and
  ratings (one byte) onto rekordbox, never playlists.
- Code that assumes Engine rows come only from the player's import:
  `cuesFromEngine`'s memory-cue reading is satisfied by rows written
  with `translateCuesForEngine({}, ...)`; `engine_artwork` treats
  `image://fileart` covers as imports; the analysis audit rightly counts
  new rows as unanalysed; the fingerprint and the full-backup advice
  rightly see the stick as changed.
- The counter-based badge goes quiet after any Seabass save; that is why
  the badge becomes baseline-based in step 12.
