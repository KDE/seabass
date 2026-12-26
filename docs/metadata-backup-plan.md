<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Metadata Backup: the DJ's own work, kept off the stick

## Why

Everything a DJ adds to a track lives only on the stick: the cues they set
in the booth, the rating they gave it at 3am, the comment reminding them
what it mixes into. The audio is replaceable -- it can be re-imported from
anywhere. The annotations cannot. They exist in exactly one place, on a
device that gets reformatted, re-exported, dropped and lost.

Seabass already has a narrow version of this (`LocalCueStore`, the "Local
Cue Backup" card, currently marked "Needs rework"). It backs up cues and
nothing else, keys its database off an XDG path rather than `~/Seabass`,
and its restore path merges cue-by-cue with no way for a user to say
"just take the backup's word for it". This is that feature, reworked and
widened to the whole of what a DJ authors.

Two cards, because pulling and pushing are two different decisions taken
at different times:

- **Metadata Backup** -- read every catalog on the stick, store what the
  DJ added, locally.
- **Restore Metadata** -- put it back on a stick that has lost it.

## What gets stored, and what does not

The rule: **store what a DJ authored, plus just enough of what the
software wrote to identify the track again.** Not a second copy of the
library.

| Stored | Why |
|---|---|
| cues and loops (position, kind, hot number, colour, comment) | the whole point |
| rating | authored, and lost on re-import |
| comment | authored |
| genre (#368) | authored; in a table of its own, `genres`, beside its date and stick |
| play count / last played | authored by playing; the only record of it |
| playlist membership | authored, and cheap to store |
| title, artist, filename, duration, bpm, key | identity, and what a browse view has to show |
| cover art | asked for explicitly, and it makes the browse view legible |
| stick-relative path | for display, and to say where a copy was last seen. Nothing is matched on it |
| each library's beat grid and waveforms (#149) | a grid the DJ set by hand is authored, and Analyse again or Copy Beat Grids can replace it; see "Beat grids and waveforms" |

Deliberately **not** stored: audio, and anything of an analysis beyond
what a library's own files and rows hold. The analyses were left out
until #149: they are derived from the audio file and large, and most of
them are nobody's work. But the grid a DJ fixed by hand is work, and the
only copy is on the stick, where Seabass itself may replace it; so they
are kept now, apart from the rows, as files, and a run can leave the
large part out (see below). `docs/anonymized-export.md` still leaves
them out of an anonymised export.

Cover art is content-addressed: the image is copied to
`~/Seabass/metadata/artwork/<sha256>.<ext>` and the row stores the hash.
A library where 1500 tracks share 300 album covers stores 300 files. The
hash is over the file bytes, so re-running a backup never writes an image
twice.

## Where it lives

```
~/Seabass/metadata/metadata.db              the store
~/Seabass/metadata/artwork/<sha>.jpg        cover art, content-addressed
~/Seabass/metadata/analysis/<ab>/<sha>.z    beat grids and waveforms, content-addressed (#149)
```

`~/Seabass` is `paths::localRoot()`, which honours the user's preference
and `$SEABASS_HOME`, so a test run can never touch the real store. Both
paths come from `paths::localMetadataDir()`; nothing else invents a
location.

## Identity: how a stored track is found again

This is the part that decides whether the feature works, because a
restore onto a freshly written stick has to recognise tracks it has never
seen a row for.

**Artist, title and length -- the same rule `domain::matchTracks()` uses
everywhere else in Seabass.** The key is normalised artist + title; when
either is missing, the normalised filename stands in, exactly as
matchTracks falls back. Length is not part of the key, because two
readings of one file differ by rounding. It is a guard applied to the
candidates the key finds, with the same 2-second tolerance and the same
"only when both readings are real" rule: a zero duration means unreadable,
not a zero-length track, and gating on it would split one track into two
rows the moment one catalog failed to report a length.

Length earns its place on one real case: a radio edit and an extended mix
share an artist and a title, and without it one would silently inherit the
other's cues.

**Not the file path**, which was this document's first answer and was
wrong. A path is the strongest signal when both sides are looking at one
stick -- which is why `matchTracks` tries it first -- and the weakest
thing to key a store on. The whole point of this store is that it outlives
the stick: a re-export renames folders, a rebuilt library moves
`Contents/` around, and the same track bought again lands somewhere else
entirely. Artist and title travel with the recording; the path does not.

The stick-relative path is still stored, for display and for saying where
a track was last seen. Nothing matches on it -- and `readAll()` leaves
`Track::filePath` empty rather than putting the relative path there,
which is the difference between "the path branch does not fire" and "the
path branch cannot fire". `matchTracks` treats an exact path match as
decisive and needs no other evidence, so an accidental one would be a
worse failure than no match at all.

Both keys are stored per row, not just whichever one was available:
`match_key` for artist + title and `fallback_key` for the filename,
either of which finds the row. See "Schema (v2)" for the case that
forced it.

The store is therefore keyed on the recording and not on which stick it
came from. A track is one row no matter how many sticks carry it; the
`library_id` and `stick_label` columns record where it was last seen, for
the browse view and for nothing else.

## The merge rule

Superseded the per-run conflict policy. That policy asked one question
("take the stick's version" or "keep what is stored?") and applied the
answer to every track in the run. It was the wrong question in both
directions: a run covers 1500 tracks, the stick is newer for some of them
and the store for others, and one answer is wrong for half of them.
Worse, the only honest way to choose was to know which copy held more
work -- which is exactly what the program can see and the person cannot.

One rule now, in `domain/metadata_merge.hpp`, applied per field group in
both directions:

1. **Content beats emptiness.** A field only one side has is not a
   conflict, it is a blank, and a blank is always filled. Nothing ever
   replaces a value with nothing. This is a guarantee rather than a
   preference: a catalog that fails to read a comment reports an empty
   one, and without this line a failed read would erase the comment it
   failed to read.
2. **More cues beats fewer.** A cue set is a body of work rather than a
   single value, so trading four cues for one is a loss however recent
   the one is. Only decides when the two sets actually differ
   (`cueSetsEqual`, which ignores order and sub-second drift).
3. **Otherwise the later modification time wins.**

Ties keep what is already there: two sides that disagree with nothing to
separate them are a coin toss, and a coin toss that rewrites data on
every run is worse than one that leaves it alone.

### Where the dates come from

Both sides of every comparison are a **stick's catalog mtime**, and that
is the point.

A stored value is dated with the mtime of the stick it was read from --
`authored_at`, carried forward -- not with the clock at the moment
Seabass read it. Stamping the clock would date everything a backup run
learned to today, so reading an old stick would make its months-old cues
beat a newer stick's purely by being the one plugged in second. Carrying
the source's date forward keeps the question "which stick was written
later?", which is a question about the DJ's work rather than about the
order they happened to plug things in.

`authored_at` is deliberately not `updated_at`. `updated_at` moves every
time a run touches a row, including runs that write nothing;
`authored_at` moves only when a cue, rating, comment or play count
actually changed. Conflating them meant a routine re-run over an
untouched stick dated the store later than work done elsewhere in
between, and the rule then preferred the store to that work -- silently,
and in the direction that loses the newer cues. Cover art does not count
as authored: it is not the DJ's work, and a cover arriving from a stick
must not re-date that row's cues.

Cues, Engine's own cues, rating, comment and play count each have a date of
their own, in `field_dates` (#441): that of the stick the value was taken
from. Only a value that changes gets a new one. One that a newer stick has as
well keeps its date, also when that stick's backup changes something else of
the track: a stick's date is its whole library's, so it says that the stick
still has the value, not that the DJ chose it again. With the new date, a
rating set on another stick in between would lose to the old one without being
offered. The price is the other case, where the DJ did choose the stored
rating again on the newest stick: the stick in between lists its own for
backup, and Restore Metadata does not offer to replace it there. Nothing is
taken unasked, and once it is backed up the newest stick offers its own again.

The genre (#368) keeps its date and stick in its own table, `genres`, and
never moves `authored_at`: 1.0 shares the store and has no other date for
cues, rating, comment and play count, so a genre backed up would date cues
from January as June's there. No other build writes `genres`, so its date and
stick hold whatever happens to the row. A genre only one stick reads as none
never erases a stored one, two spellings of one genre are one, and a genre
that could not be read is not backed up. Restore Metadata puts a genre only
into Engine, and only where Engine has none and rekordbox has none or the
same one.

Unasked, because one tick takes every value of the track that wins (#460). A
row therefore names each value of the backup that goes ("replaces 1 cue, 4
stars and the comment"). That covers cues, Engine's own cues, the names of
cues that stay, rating, comment, genre and a play count that goes down. A name only
added is no loss, nor one Engine gave itself ("Cue 3"), nor a colour. A play
count that goes up, the title, artist and other details are what a backup is
meant to keep fresh, and do not count as replaced; nor do cues the stick has
all of, and more. Playlists are named only where the row was last stored from
another stick, or one that is not known, and one of its playlists is not on
this stick.

A value that came from this same stick is only brought up to date, and Select
All takes the track. A value from another stick, or whose stick is not known,
is a conflict: the row is in the warning colour, and Select All leaves it to
be ticked by hand. A play count is named and never a conflict, as no one sets
it; playlists neither, as the next backup of the other stick brings them back.

A tick is for what the row said when it was set. Where the list is read again
under it (a Save that waited for a save of the stick), a track that is a
conflict now, for something its row did not name, loses its tick, and the
Save says so and does not run. And as `store()` writes, inside its
transaction, it asks once more what goes: a track that would replace anything
its row did not name, by another window's backup in between, is left as it is
and named in the summary.

Two files with the same artist, title and length share one row. The list offers
one of them, the one with the most cues. Once the row is stored, the other is
offered, and says what it replaces, only when it has more cues and would replace
some. Otherwise the first one's values stay, and nothing is said of the other's.
The two never take turns.

Which stick each value was taken from is in `field_sources`, beside
`field_dates` and holding by the same `authored_at`. A row's `library_id` does
not say it: that is the last stick the row was stored from. Only a stick that
can be told apart from every other is recorded, by its file system's UUID, its
hardware serial or a folder's path; one with just a label and a size is not
known. The id is never shown and never logged. As with the dates, a value a
second stick has as well stays the first one's, so when it is changed on the
second it is asked about once, and is the second's after that.

The table is filled once, when a store that lacks it is opened to be written.
If every row, analysis and cue record names one and the same stick, all values
are that stick's, however often it was backed up. One that names no stick
counts as another's. Otherwise only the values of rows that were stored a
single time are known. A store that can only be read has no table, and none of
its values is known.

Known limit: a second stick that stored every row again before the table was
made, with nothing left of the first, looks like the only one there ever was,
and values the first brought count as its own. Nothing in such a store tells
this apart from one stick backed up several times, which is what most DJs
have. Taking those values as unknown would hold back every track of theirs
once. The second stick's values were weighed against the first's when it was
backed up.

Restore Metadata asks the same of the stick (#463): the row names the cues
(Engine's and loops among them), the rating and the comment on the stick that
go, in the warning colour, and Select All leaves the track to be ticked by hand
and says how many it left. Every library is asked for what it has itself, so a
comment only OneLibrary holds counts, and so does an Engine rating that differs
from DeviceLibrary's. DeviceLibrary's own comment does not count, because a
restore leaves it.

The names on the stick stay with their cues. A cue name that would still go is
named, and holds the track back too. That happens to OneLibrary beside
DeviceLibrary, which gets DeviceLibrary's cue list with its names. A colour
that changes alone is not mentioned.

A cue in the first second, one within the tolerance of the backup's and one on
a pad the DJ just chose a side for hold nothing back, and a play count is never
restored. Neither dates nor stick ids excuse a value: a stick a full backup was
put back on is held back too, because its older values look the same as newer
ones from a player whose clock is behind.

`authored_at` is the date of the newest stick any of a row's values was taken
from, and never goes back when an older stick fills a blank. No field is
compared by it while the row has its `field_dates`. It speaks for all fields
of a row without them (a first backup, or one an older Seabass wrote), and
`field_dates` holds only while `authored_at` is the one it was written beside.

A stick's own date is the newest mtime among its catalog databases, via
`stick_backup::libraryCatalogModifiedAt()` plus Device Library Plus.
**Engine's `m.db-wal` is part of that and must stay part of it:** SQLite
in WAL mode writes commits to the sidecar and only folds them back on a
checkpoint, so a track re-cued in Engine last night can leave `m.db`'s
own mtime weeks old. A rule resting on the stale date would refuse to
back the new cues up *and* offer to overwrite them on a restore.

Newest of the catalogs present rather than oldest: a DJ who cues in
Engine leaves `export.pdb` untouched for months, and the older date would
say their work is older than it is.

0 means "unknown" and never wins a comparison, so a source that cannot
date itself can never overwrite work that can.

### What this changed in practice

A second backup run over an unchanged stick used to rewrite every field
it was handed, deleting and re-inserting every cue of every track,
because "overwrite" did not ask whether the values differed. The rule's
first question is whether the two copies disagree at all, so an unchanged
stick is now read and nothing is written
(`tests/metadata_store_test.cpp`, case 2).

## Restore: what it offers, and how it writes

The restore card's headline case, from the request: **tracks on the stick
that have no cue points at all, for which the store has some.** That is
the unambiguous case, it is common after a re-export, and step one of the
merge rule settles it before any date is consulted.

Beyond it, the same page offers rating and comment -- but not everywhere,
and the difference is measured rather than assumed
(`tests/pdb_rating_write_test.cpp`):

| | rating | comment |
|---|---|---|
| Engine | yes, `set_rating` | yes, `set_comment` |
| OneLibrary | yes, plain SQL | yes, plain SQL |
| DeviceLibrary (`export.pdb`) | yes, a 1-byte field at offset 89 | **no** |

`export.pdb` keeps a comment in a `device_sql_string` whose byte span is
fixed at export time, and the only write available is a re-encode into
exactly that span. So a comment can be shortened or replaced with one
that fits, and never lengthened. On the committed fixture **1160 of 1161
tracks have no comment at all**, which is a span of zero bytes -- so
precisely the tracks a restore would want to give a comment back to are
the ones that cannot take one. Growing the row is the page-allocator
problem `docs/library-health-format-divergence.md` sizes up, not a field
overwrite.

One more thing the format cannot say: rekordbox stores "unrated" and
"zero stars" as the same byte, and the reader maps 0 to "no rating". So
writing a 0 clears a rating rather than setting a zero-star one. The
store keeps the two apart; DeviceLibrary cannot.

Writes are **staged, not applied**. Restore builds one `PendingChange`
per track into the library's `LibraryEditSession`, the same pattern every
editing page uses; the page's Save writes
them through `runSaveLoop`, which backs up first. Nothing here invents a
write path, and nothing here reaches the stick without the user pressing
Save.

## Restoring one stick's backup, or one playlist

The restore page has the backup page's two pickers, in the same place and
the same order: which stick's backup to restore from, and which playlist.
They narrow **the restore**, not only the list:

- The stick picker keys on the stick the store last saw each track on,
  by its library id (`MetadataStore::stickSourcesByTrackId()`), falling
  back to the label for a row that recorded none. Two sticks called NO
  NAME are two entries. The store records the id only since it learned
  to, so one stick's older rows may carry just its label: those join the
  stick recorded with an id under that label when there is exactly one
  (`resolveRestoreSources()`), so the stick is one entry and picking it
  restores all of it. When several recorded sticks share the label there
  is no telling which the unstamped rows came from; they stay an entry of
  their own and the picker says the stick was not recorded.
- A track is in a playlist when the backup recorded it there **or** the
  stick in front of you lists it there (`restorePlaylistsOf()`): a
  rebuilt stick may have lost its playlists along with its cues, and a
  playlist created after the backup is still a playlist the DJ can see.
- Select All stages what the two pickers include, and nothing else; a track
  where something the stick has would be replaced is left (see above).
  Narrowing them unstages whatever staged track falls outside, and the
  page says how many. So the save writes exactly the in-scope tracks that
  are ticked, and every count the page shows (the toolbar's "N of M",
  the comments DeviceLibrary cannot take, the conflicts left alone) is a
  count of that set.
- The search is different on purpose: it narrows what is shown within
  the scope, and Select All still covers what it hides, because a search
  box is forgotten the moment it is cleared while the pickers stay on
  screen saying what the restore is for.

All of "in scope" is decided by `domain::proposalInRestoreScope()`, so the
list, the counts and the staging cannot disagree about it
(`tests/metadata_restore_test.cpp` cases 15 to 17,
`tests/metadata_restore_proposal_model_test.cpp` case 5).

## Beat grids and waveforms (#149)

What a run keeps, per track and per library, beside the row:

| Library | Kept | Read from |
|---|---|---|
| rekordbox (export.pdb) | the .DAT, .EXT and .2EX the row names, whole; the row's tempo | `CatalogRowRef::analysisFile`, `bpm` |
| OneLibrary (exportLibrary.db) | the same, of the files its own row names (they may be other files than export.pdb's) | the same |
| Engine (m.db) | the row's analysis columns as SQLite stores them (the bpm, bpmAnalyzed and key among them), its overview file, and whether it carries the mark of Engine's rekordbox import (#50) | `EngineAnalysisRowAccess` |

Kept as the stick holds them, not decoded: putting back needs no
encoder, and every waveform variant goes back, the ones Seabass does not
draw too. Code: `infrastructure/local/analysis_backup.{hpp,cpp}` (read
and put back), `metadata_analysis_backup.{hpp,cpp}` (the run),
`MetadataStore` (the records), `gui/edit/changes/
restore_backed_up_analysis_change.{hpp,cpp}` (the restore, a staged
change).

**Records.** Each different analysis of a library seen for a row is a
record of its own: a backup after Analyse again replaced the DJ's grid
keeps the grid an earlier one took, as far back as "History" says. A record's identity is its
parts, the row tempo, the mark, the parts it left out on purpose
(`partsNotKept`: the .EXT and .2EX with the detailed waveforms off, or one
that could not be read), the audio file's size, and the audio file's
place on the stick (`stickFile`, compared by `normalizedPathKey`, so
another case or accent form of one file's path keeps one history): two
files of one song (the same file in two folders, an MP3 and a WAV) are
one stored row, so each keeps records of its own, is compared with its
own newest, and gets its own back (`analysisFor(row, library, stickFile,
audioBytes, present)`). Where the file has none, another copy's record
stands in only where the move is certain, since the store knows only
the copies it kept and a copy never backed up is no moved one: all of
the row's records are of one stick file and that file is gone from the
stick (`present`, from the stick's own file list); or, of each stick
file's newest, exactly one has the file's audio size and its file is
gone. Anything else (an identical copy of the same size, a copy still
on the stick, a caller that does not say what the stick has) is refused
as ambiguous ("more than one copy; cannot tell which"), never another
copy's analysis, with one exception the store cannot see: where the
backed-up copy is gone and a byte-identical copy that was never backed
up is still on the stick, that copy is taken for the moved one and gets
the gone file's analysis (the same audio, so the same grid). The Restore
page passes `present` built from the `stickFileOf()` keys of the stick's
files. The same
analysis seen again only becomes the newest again. A record kept while
the audio's size was not known takes it on the first run that knows it.
Parts are files named by the SHA-256 of their bytes (deflated, the
length first), written once however many tracks, sticks and runs carry
them, and checked against their name whenever a record is about to name
one: a damaged part is written again. A record whose part is missing or
damaged reads back as Damaged (`AnalysisLookup`), never as an older
record in its place.

**History.** Of one audio file's analyses in one library the store keeps
the first ever backed up, always, and the newest record of each of the
last two other analyses (`DifferentAnalysesKeptBesideTheFirst`). An older
one that returns is the newest again and not stored twice. What makes two
records the same analysis is `analysis_sha`: the .DAT without its cue
lists and its PPTH, or Engine's beat data, track data and overview column
(unpacked), bpmAnalyzed and the timeline its beats are on (#50). So a cue
edit, or a bpm or key set by hand, replaces the record of its analysis and
pushes no other out; nor does a poorer copy (the detailed waveforms off,
an .EXT that cannot be read, Engine's overview file gone): where the
newest record of an analysis lacks a part an older one has (`parts_held`),
the fullest older one is kept beside it. When a place is needed, Seabass's
own grids go before any other (`DropSeabassGridsFirst`, a working
assumption), so that Analyse again run twice cannot push out a grid the DJ
made; the first record and the newest stay whoever made them. A history
is three records, and at most seven: the first, and two of each of three
analyses. The same analysis for another audio size counts
as different, since a restore takes only the size on the stick. The
history is cut in the commit's transaction, only for files that commit
touches; the sweep takes the parts.

**Each stick has a history of its own** (decided 7 December 2026: a lost
stick is what a backup is for), by `MetadataStore::stickKeyOf()`: the
stick's `libraryId()`, as the edit lock and the store's rows use it.

- Renamed: the same stick where the filesystem has a UUID; where it goes by
  label and capacity, a new one.
- Reformatted: a new stick. The old one's history stays and can be picked.
- Cloned byte for byte: the same UUID, so it shares its original's history;
  nothing tells the two apart.
- Restored from a Seabass stick backup: what counts is the filesystem it is
  restored onto. The same stick, not reformatted, goes on with its history;
  another has its own.
- No UUID: by label and capacity, so two sticks of the same name and the
  same size share one history; nothing tells them apart.
- Nothing to tell it by (no UUID, no label): by the name of the folder it
  is mounted at, on Windows by its drive.

Equal parts are one file however many sticks have them. Records of before
(tables of version 1, stick "") are a history no run adds to or cuts. The
first Metadata Backup of each stick after that keeps its analyses anew, as
records only.

A restore takes the stick's own record for the audio's size; where it has
none, the newest of any stick (a default, `AnalysisFrom`, easy to change).
The page can also pick one stick's, a lost one's or the earlier backups'
too, which a replacement needs once it has been backed up itself.

**What a record lacks** comes from the newest record that has it of the
same analysis (`analysis_sha`), audio size, file and stick: the .EXT and
.2EX, and Engine's overview file. So a .DAT changed by a cue edit and kept
with the detailed waveforms off is put back with the waveforms of the
fuller record kept beside it. Where no record has the .EXT:

- files gone: the .DAT goes back alone, and the row says that the detailed
  waveforms are not in the backup;
- the stick has an .EXT of another grid than the one put back (its PQT2
  against the kept PQTZ, `leavesTwoGrids()`): refused, with the reason. A
  working default, not a decision of Sebastian's
  (`RefuseTwoGridsInOneSet`).

**Cues and lost analysis files.** rekordbox's cues live in the .EXT. A
track's cues are offered to DeviceLibrary and OneLibrary only where the
.EXT is on the stick or the same save brings it back
(`MetadataRestoreProposal::cuesGoTo()`); the row says why not, and one with
nothing else to write has no tick. Engine's half goes all the same. One
that turns up during the save (a file gone since, an analysis refused)
leaves that track's rekordbox half alone: a summary note counts them, the
rest is saved, and the row stays on the list. Ticking such cues ticks the
beat grid too where it fills a gap. Where it would replace another, they
wait until the DJ ticks it.

The files put back may hold older cue lists than the cues written into them
(a fuller record's .EXT). Those places were never the stick's, so the cue
origins record (#192) goes by what the stick had before the files went back
(`noteCuesBeforePutBack()`).

A .DAT lost on its own comes back with the cues the stick's .EXT has now in
its older lists (hot cues 1 to 3, the memory cues), not the backup's. Cues
written to Engine from the backup's whole milliseconds leave one under 2 ms
away where Engine has it (`keepExistingPlaces()`, as in Sync).

A library that lost its files lost its cues with them, also where Engine
still has the same ones. Those are offered to the library that lost them
(`offerCuesWhereLost()`), unticked as Q6 asks. Where Engine's differ from
the backup's, none are: Engine's are the ones the merge rule keeps, the row
says so, and Sync Cue Points copies them (a working default too).

A library that cannot be given its analysis does not keep the others from
theirs, except rekordbox's two where they share one set of files: both or
neither, and refused where their backups differ. A copy whose record cannot
be told from another's counts as refused only where it has lost its own.

**Seabass's own grids** are kept like any other, marked
(`BackedUpAnalysis::seabassGrid`, `analyses.seabass_grid`): the stick's
analysis ledger has the fingerprint of this grid for this file and
library. Unknown (NULL) where the stick has no ledger, it cannot be read,
or it lists only part and has no line for the file. Not part of a record's
identity. A grid marked once stays marked, as it is the same grid, on
every later record of the same analysis too; an unknown one the ledger
names later is marked on the next run. A ledger lost pends no Save.

**Engine 1.x** (m.db at the library folder's top, no Database2): nothing
of it is backed up; the run's summary says so in one line.

**Schema.** Two tables, `analyses` and `analysis_parts`, with a version
of their own (`beat_grid_tables_version`, at 2): the store stays at 4,
so every shipped Seabass opens a store this one wrote, and this one gives
a 1.0.x store the tables with its rows intact
(`metadata_analysis_backup_test`'s store cases). `CREATE TABLE IF NOT
EXISTS` leaves a table of an older shape as it is, so tables without a
version (a development build before it; no released Seabass wrote them)
are dropped and made anew, their records gone and their parts left to
the sweep. Tables of version 1 are made anew as version 2, their
records kept. Tables of a newer version are a
newer Seabass's and are left exactly as they are: this build neither
backs up nor gives back beat grids and waveforms with them, sweeps
nothing, and the run says why ("made by a newer Seabass"); the scan
counts nothing to keep. A later change to their shape raises the version
and migrates. A row deleted takes its
records with it (ON DELETE CASCADE); the parts no record names any more
are swept at the end of each run, only once an hour old. A run touches
every part it finds there and will name, and the sweep takes each part
inside a write transaction that checks again that no record names it and
that it is still that old; a run's commit, in its own write transaction,
checks every part its records name is still there and leaves out (and
names) a record whose part a sweep took. A run that fails takes away the
parts it wrote by the same rule, never one another run has touched since
(or written at the same moment): each is given the clock's time, to
compare later, before it is renamed into place.

**A run.** After the rows are stored, in the same Save, one tick a track
(`runStoreTask`), over every stored track on the stick
(`MetadataStore::rowIdsFor()`), not only the ones the Save stored: a grid
replaced by Analyse again, Copy Beat Grids or a player, with nothing else
changed, is kept too, and a store a 1.0.x Seabass filled gains the
analyses of all its rows. The scan counts the stored tracks whose
analysis the store does not hold as the stick has it (`countOnly`), and
those are staged (`analysesToKeep`, in `pendingCount`): Save is there to
press when only analyses changed. Unstaged with the rest, a Save keeps
the analyses of the tracks it stores only.

Each part is written as it comes, under a name of its own (pid, clock,
serial) and renamed into place; at the end one flush of the filesystem
(`flushFilesystemOf`; on Windows, where there is none, one `_commit` per
file, all at the end) and then every record in one transaction. A record
whose row was taken out of the store since is left out and named; the
rest of the run is kept. A run whose analysis phase fails after the rows
committed says so: the rows are kept, and the result names what failed.

What a run skips (`SkipAnalysisFilesUnchangedSinceLastRun`), only where
the newest record's parts are all on disk at the size they were written
(one gone or cut short is read again and named):

- rekordbox and OneLibrary: the .DAT is read every run and compared with
  the record's (it is small, and a player without a clock writes fixed
  times); the .EXT and .2EX only where their place, size or modification
  time changed, the time compared to the second, exactly (a tolerance
  would let an .EXT rewritten at the same size pass); and the row tempo
  and audio size must be the same. A file left out of the record (damaged,
  or over the limit) is in the stamp all the same: it pends no Save after,
  and is not read again until the set's files change (a rewrite of it
  does). Chosen over retrying it every run, which would keep a Save
  pending for a file that stays damaged: it is named on the run that
  reads it and, as still left out, on every run after while the record
  lacks it.
- Engine: a fingerprint of the row's analysis columns, its mark and its
  overview file's size and time (`engineAnalysisStamp()`).

A run reads without the stick's lock (a save holds it for writers only),
so a set a save rewrites while it is read could be kept half before and
half after. Chosen: no read lock; after reading, the set's stamp and its
.DAT (an Engine row's stamp) are checked again, and one that moved is
not kept this run, named, and read again on the next.

A part damaged on disk at the same size is not caught by the skip, which
checks each newest record's parts by size only (hashing every part of
every record on every run costs a read of the whole store): known, and
caught where it matters, at a restore, which reads the part back against
its name and reports the record Damaged. The skip does not see it, so
the part is written again only on a run that reads the track off the
stick anyway: once the set's files (or the Engine row) change, or the
audio size.

Parts of tracks forgotten on the Metadata Backup page (their records go
with the row) stay on disk until the next backup run's sweep takes them.

A file over the part limit (64 MiB) on the stick is not kept, and named.
Every problem (a library's analysis that cannot be read, a part left out,
a record damaged on disk, a record left out at the commit) goes to the
log with the track's name, and the page's summary gets the count and the
first twenty (`lastRun`: `analysisProblemCount`, `analysisProblems`).
The page says what is staged ("the beat grids and waveforms of 3 tracks
to keep") and, after a Save, what was kept, the problems counted with the
first twenty named, and a failure after the rows.
Nothing is held in memory but the records' names.

**The detailed waveforms' tick box** on the page, with a stick read:
"Back up detailed waveforms", the setting below, and under it the size of
the stick's .EXT and .2EX files (every set once, tracks not stored yet
too; an upper bound, since parts are deflated and shared) and what all
kept beat grids and waveforms take on disk. Toggling it counts again what
there is to keep and leaves the page's ticks alone. Off, a record that
has the detailed waveforms is good as it is where the .DAT, the tempo and
the audio size are the same, so nothing is kept again; on, the tracks
kept without them are there to keep.

**Cue origins (#192).** A technical choice, not one of the answers on the
ticket: a run keeps each stored track's record block in a small table of
its own (`cue_origins`: the row, the stick, the record's key), the newest
only, with the older one's lines the new one lacks while their cues are
still where those lines left them, on the stick or in the backup, or while
a line of the new one starts where they ended: the stick lost its record in
between (`domain::withLinesKept()`). A restore joins such lines, so the cue
has its first place again. In the row and not a part file: a block is a few
hundred bytes. One gone from the stick stays in the backup; a damaged one is
named and not kept; a newer Seabass's is named once, and its block in the
backup is never replaced. A new or changed record alone is something to
keep, counted apart.

It goes back with the track's cues or its analysis files, for each cue the
stick's record says nothing of (all of them where it is gone or damaged):
this stick's, else the newest of any stick for a file at the same place,
and that only for cues the restore writes to a new place. Of it, the places
of the lines whose last place is where a cue is or goes
(`domain::withBackedUpLines()`); a cue the DJ placed since keeps its own
line. Names and colours are the cue's own, the line's only
where it has none. On the stick before the cues, also before analysis
files with cues in them (#241). A stick that lost only its records, with
nothing else to restore, is offered nothing.

**Choices, each a constant in `analysis_backup.hpp` so it can turn**
(the design answers are on the ticket, 6 and 7 December 2026; that times
are compared exactly, and that "first" is the first ever backed up, are
working assumptions, still open):

| Constant | Default | What it decides |
|---|---|---|
| `BackUpDetailedWaveformsByDefault` (setting `metadataBackup/detailedWaveforms`) | on | the .EXT and .2EX, most of the size, are kept; off, the record says so, and a restore puts back the .DAT and leaves the stick's .EXT and .2EX as they are, saying so |
| `RefuseWhereBackupLacksAPart` | on | a restore never leaves two analyses mixed unsaid: a stick file of the set the backup lacks and did not leave out on purpose (Engine's overview file too) refuses it; nothing is deleted to make them match |
| `RestoreKeptCueListsWithoutCues` | off | a set whose files are gone goes back without the kept cue lists unless the cues go back in the same restore |
| `RestoreOntoAnotherAudioSize` | off | an analysis of another encoding (another size, an ID3 edit too), or of an unknown size, is not put back |
| `RestoreRowTempoOnlyWhereItFollowsTheGrid` | on | rekordbox and OneLibrary: a row's tempo goes back only where it is its current grid's tempo; one set by hand since stays (their key is not kept). Engine keeps its key with the columns: its bpm goes back only where it equals its bpmAnalyzed, its key only where it equals its analysis record's; the grid lock is never changed |
| `DifferentAnalysesKeptBesideTheFirst` | 2 | the history above |
| `DropSeabassGridsFirst` | on | which analysis leaves the history first (a working assumption) |
| `SkipAnalysisFilesUnchangedSinceLastRun` | on | the skip above |
| `KeepTheDatWhereASiblingIsDamaged` | on | a damaged .EXT or .2EX (or one over the part limit) is left out and named, the .DAT kept; a restore leaves the stick's as it is |

The whole feature has its own setting too
(`metadataBackup/beatGridsAndWaveforms`, on).

**Putting back.** rekordbox and OneLibrary: the kept sections with the
stick's cue lists (the DJ's, restored or not on their own) and the
stick's PPTH (an export since may have moved the audio), every file of
the set written beside first and then moved into place (the file there
moved aside first), each read back, a failure part way moving back what
moved: all of the set or none, except on a crash part way, where Undo
Last Save puts the set back from the save's backup. Leftovers of an
earlier write beside the set are taken away first; a set an earlier
write left cut short (a file moved aside, its place empty) is refused.
Where putting a file back fails too, the error says which, and the
save's rollback puts it back from its backup. A `.seabass-old` left by a
crash part way can outlive Undo Last Save (Undo puts the set's own files
back, not the leftover beside them); the next restore of the set takes it
away first. Engine: through
`LibdjinteropEngineCueWriter::putBackAnalysis()`, the overview file
first and then the columns in one transaction (a failure puts the file
back). The grid goes on as kept, never moved: a marked row's beatData is
already on Engine's timeline (the player moves a marked row's hot cues
on its first load and only draws the grid 52 ms early for that load; it
never rewrites the beatData: Prime 4 and Go+, 2026-11-22). On the row it
goes to, the mark follows the rule of every grid write: a row without
cues loses it; a marked row with cues has them moved onto Engine's
timeline and loses it where the shift is known, else keeps both. Not yet
checked on a player: that restore is owed a hardware round.

The restore is `RestoreBackedUpAnalysisChange`, a staged change: the
save backs up every analysis file, export.pdb, exportLibrary.db, m.db
and both ledgers first, so Undo Last Save puts back every byte
(`restore_backed_up_analysis_change_test`). After the commit the
analysis ledger keeps a library's grid as Seabass's only where the grid
put back is the one it records, and the beat grid ledger lets go of the
track where Engine's grid is not its own any more.

**On the Restore Metadata page** it is a choice of its own, "Beat grids and
waveforms", off each time the page is read. Turned on, every track of the
stick that matches a stored one is compared with the newest backed-up
analysis (`AnalysisRestorePlanner`; the one for the audio file's size
first), one library at a time: the .DAT without its cue lists, the .EXT and
.2EX only by whether they are there (from the same analysis as the .DAT,
and the better part of 2 GB to read), Engine's rows by their columns and
whether the overview file is there. A track gets one offer for all its
libraries:

- a gap (no library has another analysis, something is gone): ticked;
- a conflict (a library has another grid or overview): listed, unticked,
  and never ticked by Select All;
- refused, with its reason in a count above the list: audio gone or
  another size, more than one copy, a damaged backup, a part on the stick
  the backup lacks, a row that names no analysis file. A refusal alone
  lists no row.

A row with cues, a rating or a comment to restore has a second tick for its
beat grid; on a row without, the row's tick is the beat grid's. The
analysis is staged ahead of the track's cues and in one unit with them, so
files that are gone are there when the cues are written; the kept cue
lists go back only where the cues are ticked. The change holds the
record's id, not its bytes, and reads it in the save. Turned off, the
beat grids leave the save and the list. A half that a save landed leaves
the row, the other stays on offer. Only the newest is offered: there is no
way yet to pick an older one from the history.

**What it costs.** `metadata_analysis_backup_benchmark` (built with the
tests, run by hand) on miro, 7 December 2026, a Release build, the
machine loaded by other work (load average 16 to 25 on 16 cores), the
stick and the store both on the local NVMe disk with a warm page cache
(the stick had just been written). These are not the times of a real
stick: over USB a first run reads 1.6 GB off the stick and is bound by
that, and every run reads each .DAT (about 15 MB here) and stats the
rest. A stick of 5,000 synthetic six-minute tracks, each a .DAT, .EXT
and .2EX built by `buildAnlzFiles()` from a random waveform of its own
(1,649 MB of analysis files, about 330 kB a track), each named by an
export.pdb and a OneLibrary row, plus the anonymised library's 1,469
Engine rows (257 of them analysed). The scan's count is the pass the
page makes before a Save to offer the analyses to keep; the Save finds
the stored rows of the whole stick, then keeps.

| | First run | Second run, nothing changed |
|---|---|---|
| the scan's count | 18.0 s, 5,257 tracks to keep | 1.2 s, none |
| the Save | 87.4 s (rows found 0.2 s) | 1.2 s (rows found 0.1 s) |
| records | 10,257 added | 10,257 skipped, none added |
| parts written | 15,235 files, 1,360 MB | none |
| metadata.db | 11.3 MB (with the 6,469 rows) | same |
| peak memory of the process | 49 MB | 49 MB |

Random waveforms are the worst case for deflate (the store is 82% of the
stick); a real track's waveforms are smoother and keep smaller. The CPU
goes into deflate and SHA-256: where a first run is too slow, a faster
deflate level for the waveforms is the lever. A Debug build takes
about three times as long. The run makes its parts durable with one
flush of the filesystem on Linux and macOS; on Windows it commits each
part, all at the end of the run, and that has not been measured.

Through the page (`metadata_backup_controller_test`, a Debug build, the
anonymised library of 2,920 tracks on a RAM disk): reading the stick with
1,708 stored tracks' analyses to keep takes 1.9 s, the Save keeping them
8.2 s with the read after it, and reading the stick again 2.8 s.

## Waveforms on the rows

An opened row on either page shows the track's waveform with its cue
positions on it, which answers "where are these cues" better than a list
of timestamps. The rows draw it from a stick, not the store (the store's
analyses are for putting back), so the picture comes from a stick's own
analysis through `PlaybackController::waveformFor()`: the stick being
backed up on the backup page, the stick being restored to on the restore
page. The store's own browse list has no stick behind it. Wherever there
is no waveform, the cues are drawn on a flat line and hovering it says
why: "Waveform not part of backup" on the store's own rows, and "No
waveform on the stick for this track" on a stick's rows, where the
missing one is the stick's (never analysed, listed only by OneLibrary).
A row without a track length still shows its cues: they are placed
against the span they cover (the last cue or loop end plus a tenth, at
least 30 s), and since that line is not the track, hovering a cue says
its time and hovering the line says the length is unknown
(`WaveformView.placeCuesWithoutLength`, which only these rows turn on).

Read for the opened row only: the `WaveformView` is not even built for a
collapsed one, and `tst_MetadataRestorePage.qml` fails if opening the page
reads a single waveform. Measured there on the committed anonymized
library, which folds to 3,015 stick tracks and 2,753 proposals: the list
opens in 74 to 200 ms, and opening one row, reading its ANLZ waveform off
the stick, takes 38 to 107 ms (xvfb, software GL, a Debug build).

## Browse

"A lightweight way to browse it": one page, one list, a search field over
title/artist/filename. Per row: cover art thumbnail, title, artist,
duration, rating, cue count, and the stick label it was last seen on.
Selecting a row shows its cues.

Lightweight means the list is fed by a SQL query with a LIMIT, not by
reading the whole store into memory and filtering in QML. A store that
has seen a few thousand tracks is small; one that has seen ten sticks
over a year is not.

## Schema (v2)

v2 added `fallback_key` and `authored_at`. On the second, see "Where the
dates come from" above. On the first: v1 stored whichever key happened to be
available, which meant a track catalogued without an artist was filed
under its filename, and when the DJ later fixed the tags the next backup
looked it up under the strong key only, found nothing, and stored a
second row -- with the first row still holding the cues. Two keys per
row, either of which finds it, is what makes that one track instead of
two.

A version-1 store is migrated in place rather than moved aside, which is
the one exception to the pre-1.0 no-migrations rule and exists for the
same reason the move-aside does: this store may hold the only copy of
cues a reformatted stick no longer has, so "we changed the schema" must
not cost them. The change is one added column.

```sql
CREATE TABLE tracks (
  id INTEGER PRIMARY KEY,
  match_key TEXT NOT NULL,         -- normalised "artist|title", empty if the track has neither
  fallback_key TEXT NOT NULL,      -- normalised filename; either key finds the row
  relative_path TEXT NOT NULL,     -- where it was last seen, for display only
  filename TEXT NOT NULL,
  title TEXT, artist TEXT,
  duration_seconds REAL, bpm REAL, music_key TEXT,
  rating INTEGER,                  -- NULL means unrated, never 0
  comment TEXT,
  play_count INTEGER, last_played_at TEXT,
  artwork_sha TEXT,                -- -> artwork/<sha>.<ext>
  artwork_extension TEXT,
  library_id TEXT, stick_label TEXT,
  source_format TEXT,
  first_seen TEXT NOT NULL,
  authored_at TEXT NOT NULL,       -- date of the newest SOURCE stick a cue/rating/comment was taken from
  updated_at TEXT NOT NULL
);
CREATE TABLE cues (
  track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
  kind TEXT NOT NULL,              -- 'memory' | 'hot'
  hot_number INTEGER NOT NULL,
  position_ms REAL NOT NULL,
  color TEXT, comment TEXT,
  is_loop INTEGER NOT NULL, loop_end_ms REAL NOT NULL
);
CREATE TABLE playlists (
  track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
  name TEXT NOT NULL, position INTEGER NOT NULL
);
CREATE TABLE schema_version (version INTEGER NOT NULL);
```

`rating` is nullable and never written as 0 for "unrated" --
`domain::Track::rating` is an `optional<int>` for exactly this reason and
flattening it here would throw the distinction away on the way in.

## What the restore page says out loud

A page that silently declines to write a field teaches the DJ that the
field is unreliable. One that names the format and the reason teaches
them something true about their own library. So when a scan finds tracks
whose comment only DeviceLibrary catalogues, the page says so before the
save rather than the log saying so after it:

> N tracks' comments cannot be put back: they are catalogued only in
> DeviceLibrary, which stores a comment in a fixed space decided when the
> stick was exported and cannot make room for a new one. Their cues and
> ratings still go back. Engine and Device Library Plus take comments of
> any length.

## Order of work

1. `MetadataStore` plus its test: schema, upsert under both policies,
   `readAll()` as a `LibraryReader`, artwork intake. Qt-free.
2. `backUpMetadata()` use case: catalogs in, summary out, progress and
   cancellation through the existing ports.
3. `planMetadataRestore()` use case: store + stick tracks in, per-track
   proposals out. Pure, and the piece most worth testing directly.
4. `MetadataBackupController` and the backup card and page.
5. Browse page.
6. `MetadataRestoreController`, the restore card, staged writes.

## What would make this wrong

- Storing analyses inside the database, or as anything but the stick's
  own bytes. #149 keeps them as content-addressed files beside it, each
  read and written once, a run skipping what did not change: the store
  stays a metadata store that also keeps the grids a DJ may lose, not a
  slow, partial stick backup.
- Keying tracks by path. The feature exists so metadata survives the
  stick, and a path is a fact about a stick.
- Writing to the stick outside the edit session. Every other write path
  in Seabass backs up first; this one does not get an exception.
- A per-track conflict prompt, and equally a per-run one. See the merge
  rule above for why the question itself was wrong.
- Treating a missing field as a conflict. Filling in a blank is not
  overwriting.
- Keying the merge rule on when Seabass looked at a row rather than on
  when the DJ changed it. See `authored_at`.
- A second list of catalog files to stat. `m.db-wal` is the whole
  difficulty; one place should know about it.
- Letting a filename fall back onto another track's row. A strong-key hit
  is decisive even when it ends in no match: artist and title naming a
  row that is then rejected on length means "different mix, new row", not
  "go and look by filename".
- Letting an empty reading overwrite a stored value -- of an authored
  field or of an identity field. A catalog that has lost a track's tags
  reports no title and no artist, and writing that through would blank
  the title on a row that has one and strip it of the key it was found
  by.
- Letting the browse page read the whole store to show twenty rows.

## Two writers against one database, and how that was closed

`RestoreMetadataChange` writes a rating into `export.pdb`. Clean Up and
Sync write the same file through a `FormatWriteSession`, which for a
large enough batch redirects them to a local scratch copy and copies the
whole file back when the save finishes. Both features share one
`LibraryEditSession` per library, so both can land in a single save --
and while each feature kept a session of its own, the two wrote
*different files*. Whichever committed last won: the session's copy, made
before the rating was written, silently replaced it while the page
reported the restore as applied.

The same hole was open for Engine and OneLibrary, not just `export.pdb`:
any change writing a catalog database directly loses to another change's
scratch commit.

`FormatWriteSession`'s own class comment had promised the fix all along
-- "every change of one save that writes the same catalog uses the same
copy" -- but each feature obtained its session under a per-feature key,
so the promise held only *within* a feature. It is now obtained through
`sharedFormatWriteSession()`, keyed on the database file. One copy, one
commit, nothing to race, and every writer in this feature points at
`session.writeRoot()` rather than at the stick.

Two smaller things fell out of it. The rating is written and committed
per rated track rather than buffered across the save: `PdbRowWriter`
reads the whole file at construction and refuses to commit if anything
changed underneath, so holding one open across a save that another change
also writes is a guaranteed loser. And rekordbox cues still go to the
real catalog folder, because they live in per-track ANLZ files rather
than in `export.pdb` -- the same split `makeContext()` draws in Clean Up.

`tests/restore_metadata_change_test.cpp` case 7 drives it: a session that
really is scratching, a real restore change, and the rating read back off
the stick's own `export.pdb` afterwards.

### OneLibrary cannot use a scratch copy at all

Found while testing the fix above, and it outranks it. `exportLibrary.db`
is a **WAL** database -- `PRAGMA journal_mode` returns `wal` on the
committed fixture. A save holds its writers open across the commit, so in
WAL mode the rows it wrote are still sitting in `exportLibrary.db-wal`
waiting to be checkpointed, while `FormatWriteSession` commits by copying
the single `.db` file back.

That loses this format's writes in **both** directions, which is why it
took a test rather than an argument to see:

- writes routed through the scratch copy are stranded in a `-wal` file
  nobody copies;
- writes sent to the real file instead are overwritten by the scratch
  copy when it is committed.

Both were measured. The second had a test passing over it for a while
because the synthetic fixture it used was not in WAL mode, unlike a real
stick's database.

So `sharedFormatWriteSession()` now forces `itemCountHint` to 0 for
`onelibrary`, whatever the caller asked for: the session declines the
scratch copy, `writeRoot()` is the real root, and every writer in the
save agrees on one file again. The optimisation was never actually
available for this format -- it only looked available, and looked it
while quietly dropping writes. Engine's `m.db` is a rollback-journal
database and keeps its scratch copy.

This is not specific to Restore Metadata: Clean Up, Sync and Library
Health repair all route OneLibrary writes through the same sessions, so
the same loss was reachable from any of them. The real fix, if the
optimisation is ever wanted back, is for `FormatWriteSession` to
checkpoint and close a format's connections before copying -- or to copy
the `-wal` and `-shm` alongside the database.

### The same WAL premise reaches the backups -- closed

This section used to record an open gap, and it is kept because the
reasoning still explains the code. If `exportLibrary.db` (or Engine's
`m.db`) is a WAL database, a copy of the `.db` alone is not a copy of the
database: committed rows can still be sitting in `-wal`. A backup that
took only the `.db`, restored beside a newer `-wal`, would have SQLite
replay the one over the other -- a restore that quietly does not restore,
or trips the WAL checksum.

Fixed by the whole-tree data-integrity audit (`e90dc7ff`), in the backup
format as this section said it belonged: the per-save backup captures a
database's `-wal` and `-journal` along with it
(`SaveContext`, `save_context.cpp`), and the per-save restore removes a
`-wal`/`-shm`/`-journal` the archive does not hold before putting the
database back (`filesystem_backup_store.cpp`).

### What was on the old footing -- closed, and why the rest is safe

Sharing the session fixed the lost write for the features that take
theirs from `sharedFormatWriteSession()`. Four changes used to write their
catalog at the real root instead, and so could lose to another change's
scratch commit in the same save. Where they stand now:

| Change | Status |
|---|---|
| `RemoveJunkCueChange` | Joins the shared Engine session (`e90dc7ff`) |
| `MergeCuesChange` | Joins the shared Engine session (`d21220ff`) |
| `AddCueChange` | Still writes Engine's `m.db` at the real root -- safe, see below |
| `CopyCuesChange` | Still writes Engine's `m.db` at the real root -- safe, see below |

The two that remain are safe for a reason that has nothing to do with the
session: the lost write needs a scratch-copying change **in the same
save**, and a save can only ever hold one page's changes.
`LibraryEditSession::stage()` refuses a change whose `owner()` differs
from the batch's while anything is staged, and a change's owner is its id
prefix. Add Cue's changes are all `addcue:` and Copy Cues' are all `dup:`;
neither page stages anything that asks for a scratch copy (only Clean Up,
Sync, Restore Metadata and the Library Health repairs do). So nothing can
be committed over them.

That safety rests on the one-page-per-save rule, not on the write path.
If a page ever stages Add Cue or Copy Cues alongside a scratch-copying
change, move them onto the session the way `d21220ff` moved Merge Cues.

The OneLibrary mirror is deliberately not behind a session anywhere:
every mirror write passes the real PIONEER root to
`sharedOneLibraryWriter()`, so they all agree on one file and one writer,
and `exportLibrary.db` is never given a scratch copy (see "OneLibrary
cannot use a scratch copy at all" above).

One more thing this made ordering-dependent. The scratch decision is
taken once, by whichever change reaches the session first, from that
change's `itemCountHint`. Stage a rekordbox Sync or a single metadata
restore before a five-hundred-item Clean Up and the Clean Up loses its
scratch copy -- five hundred direct `export.pdb` rewrites instead of
one. It costs speed and never correctness, but it is a coin flip rather
than a bound. Taking the largest hint seen, and deferring the decision to
the first write, would remove it.

## Relationship to Local Cue Backup

Local Cue Backup was the narrow ancestor of this: cue backups kept on this
computer across every stick, restored into one catalog at a time. It was
marked deprecated once this shipped, on the grounds that two features
backing up overlapping data to two different databases is worse than
either alone, and its page was removed on 2026-09-14 (the audit's open
decision (2)).

What went: `LocalCuePage.qml`, `LocalCueController`, and the "Local Cue
Backup" card on the Home page's no-stick block.

What stayed, on purpose: `LocalCueStore` and `MergeCuesChange`, which no
page uses any more. They are the only code that can read the cue
snapshots a user already saved with the old page, and deleting them would
strand that data rather than retire the feature. `domain::LocalRestorePlanner`
stays for a different reason: its `mergeCues` is the cue union Clean Up
and catalog collapsing both use. Whether to offer a one-time import of old
snapshots into the metadata store, and then remove the store, is not
decided.
