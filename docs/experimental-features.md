<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Experimental features

Features gated behind `AppSettingsController::experimentalFeaturesEnabled`
(Preferences → System → "Enable experimental features"). On by
default on master and on the release train (`Seabass/X.Y`) alike: the test
releases of a train ship with it on, so testers see what is being built
(Sebastian, 2026-11-23), and 1.0 shipped with it on as well. Nothing turns
it off for a release; that would be the default in `AppSettingsController`'s
constructor, changed on the train by hand. A setting stored by an earlier
install wins over the default. See that property's own doc comment and
`ActionCard.qml`'s `experimental` property for how the gate works, and the
`SEABASS_EXPERIMENTAL` CMake option for the build-time switch: with it off
the toggle is compiled out and `experimentalFeaturesEnabled` is a constant
false, so every experimental feature is hidden. It compiles out nothing
else (QML has no conditional compilation), so a graduated feature is in
such a build like any other.

New non-trivial features default to this list. Move an entry to "Graduated
to stable" (and drop `experimental: true` from its `ActionCard` and the
`ExperimentalBadge` from its page) once it's
seen real, successful use — most importantly, an actual write/apply path
exercised live against real hardware, not just a read-only scan. A
graduated entry keeps whatever checks it still owes, written as "Still
owed": graduating says the feature is for everyone, not that every
platform has been through it.

Deliberately *not* gated: edit mode, the per-library edit lock,
cancellation, and the process guard (`docs/edit-mode-and-cancel.md`).
They exist to keep the user's data safe, so they are on for everyone
from day one.

## Currently experimental

- **Track import** (added 2026-11-25) — audio files and folders from
  the computer put onto the stick as tracks, without rekordbox. Ways in,
  all in Browse and all shown only with Experimental on: a playlist's
  menu ("Import tracks...", "Import a folder..."), files dropped on a
  playlist row, on "All tracks" (no playlist), on the empty part of the
  playlist list or its last row (a new playlist, named in a dialog), and
  on the track list (the playlist shown, at the row dropped before when
  the list is in the playlist's own order). `TrackImportController`
  reads, plans and rehearses the batch off the GUI thread and stages it
  into the stick's session; Save copies each file, verified, and writes a
  row into every library the stick has (`ImportTrackChange`: export.pdb,
  exportLibrary.db, Engine's m.db), then the playlist entries. One batch
  at a time, into a session with nothing else staged. Before anything is
  staged, Seabass analyses each file with its own analyser
  (`lib/musicanalyze`): the beat grid, the waveforms and, for a file
  whose tags name none, the key. The save writes them as rekordbox's
  three analysis files (.DAT, .EXT, .2EX) named in both Pioneer rows, and
  into Engine's row, which is then marked analysed. The cover in the
  file's tags goes into every library. The plan counts the room all of
  that takes on the stick (`domain::importSideWrites`), not only the
  audio. Switching Experimental off stages nothing new; what is staged
  already stays, for Save or to be taken back.

  Until Save the staged tracks show in the track list, read from the
  staged changes themselves (`TrackImportController::stagedImport`): in
  "All tracks" at its end and in the playlist at the place the save gives
  them, greyed and in italics as a staged add is, marked "new", with
  their tags, the analysis's tempo and key, and the file's cover. They do
  not play, open their details, drag or take part in Merge, Find matching
  or Add to until saved, and say so. "Don't import" in a row's menu takes
  that one track back with its playlist entry; the rest of the batch
  keeps its place, and the last row takes the batch back whole, the new
  playlist with it. The preparing has one bar from the drop to what is
  staged (`ImportBar`), each step a stretch as long as its planned work,
  the steps with their counts in the strip's panel. Escape stops it from
  anywhere on the page but a text field, the open strip (where it closes
  the panel) and a dialog or menu.

  **Analyse again** (added 2026-11-26), in a playlist's menu: every track
  of the playlist analysed again from its audio file on the stick, one
  change staged per track (`ReanalyseTrackChange`). The new grid and
  waveforms replace the old ones; everything else in the analysis files
  stays as it was, and a key a row has is never replaced. A track is left
  alone, with its reason, when its file is missing or not the size its
  rows say, when the analysis finds no grid, and on Engine when the
  player's grid was locked or moved by hand. Cue points and loops sit on
  beats of the old grid, so the save can move them onto the new one. A
  review lists each track whose cues would move and by how much, and a
  switch per track says whether they move. Tracks whose every move is
  under a threshold (10 ms unless changed, 0 to 100, kept in the
  settings) start switched on; the rest start off and wait for the
  person. A switch set by hand stays as set when the threshold changes.
  A track whose grid changed too much to carry its cues keeps them where
  they are.
  Engine need not hold rekordbox's cues: each library's own move where
  they are, one only Engine holds is listed as such, and one of those
  that is on no beat stays and is named. Nothing is copied from one
  library into another. A cue that moves and was changed in a library
  after the review leaves all the track's cues where they are.

  **Keeping the original, and Restore original analysis** (added
  2026-11-26): before Analyse again first replaces a track's analysis
  that rekordbox made, it keeps it on the stick
  (`Seabass/rekordbox-analysis/`, one file per track): the track's .DAT,
  .EXT and .2EX as they were, and the tempo and key of its rows in
  export.pdb and exportLibrary.db. Engine's row is kept the same way it
  always was (`Seabass/engine-analysis/`). Both are written by the save,
  so a save that goes back and Undo Last Save leave them as they were.
  Beside each kept file is its record (`<name>.seabass.tsv`), small and
  written again by every save that adds to it, before the analysis files
  are written: every grid Seabass wrote over the original since, whether
  Analyse again also kept the player's analysis, and whether the original
  is rekordbox's or, where Seabass's record of its own analyses had been
  lost, only "the analysis that was on the stick before". The kept file
  and its record alone tell Seabass's grids from one changed since, for
  their track, whatever became of the analysis ledger. A grid Seabass
  wrote itself (a record lists it, or any entry of the analysis ledger
  has it) is nothing to keep, and a track only Seabass ever analysed (an
  imported one) has nothing kept. A kept original is never replaced:
  analysing again leaves the first original in place, and a track whose
  grid is neither the kept one nor Seabass's (rekordbox analysed it anew,
  or the DJ set its grid, and it was exported over the stick) is left
  alone, and Restore leaves it alone too: removing the kept original in
  Free Up Space lets Seabass analyse it again, which discards the
  original Seabass kept. Analyse again decides this on every analysis
  file it writes (DeviceLibrary's and OneLibrary's rows may name two),
  each against its own kept original, and leaves the track alone when
  its rows name other analysis files than the ones the original was kept
  from (a new export moved them, or Library Health put an accent right
  that DeviceLibrary can't take): written, the kept original would have
  no way back. A track is left as it is, with the reason in the log and
  the save's summary, when its audio file's size cannot be read or is not
  the size it was analysed at, when the analysis ledger cannot be read
  and the grid is not known, when its kept original has no record that
  can be read, and when the stick has no room for what is to be kept. A
  ledger moved aside (damaged, or reset from the command line) is
  followed by one that says it is incomplete; a track it does not list
  then has what is there kept as the analysis that was on the stick
  before, its maker unknown. Library Health's relink of a moved file
  carries what is kept, and both ledgers' lines, to the track's new name,
  as far as it can: it never fails for them, and a kept original already
  under the new name stays there. An entry it writes under the new name
  whose record cannot then be written is taken away again, and the old
  pair stays. A relink with nothing else in the save leaves an analysis
  ledger or beat grid ledger it cannot believe (damaged, unreadable)
  exactly as it is: nothing replaced, nothing moved aside, no warning,
  a line in the log. Where the analysis ledger cannot be read, the
  command line moves it aside, deleting nothing:
  `seabass-cli analysis-ledger --reset`, with the stick plugged in and
  Seabass closed (it finds the stick itself; `--rekordbox PATH` or
  `--engine PATH` names a library on it, as for the other commands). The
  save's warning and summary name the tool and point to this page for the
  command, which they cannot quote.

  Seabass can take an earlier analysis of its own for rekordbox's in
  three cases: writing the analysis ledger failed after an import (the
  save says so); Analyse again ran on a track that had nothing to keep;
  or the stick's Seabass folder was deleted, or the stick copied without
  it. A later Analyse again then keeps that earlier analysis of Seabass's
  as the original, and Restore puts it back rather than rekordbox's. No
  data is lost: rekordbox's own analysis was no longer on the stick in
  any of the three, and what Restore puts back is what was there before.

  Restore original analysis in a playlist's menu and Free Up Space's list
  of what is kept are not behind the Experimental switch: with the switch
  off they still show, but only when something is kept on the stick,
  since they are the way back from Analyse again. With nothing kept,
  neither shows at all. The row menu's restore of one track and the
  original in the zoomed waveform (below) are Experimental.

  "Restore original analysis", in a playlist's menu, puts back what is
  kept for each of its tracks, in every library that has something kept:
  the analysis files as they were, except for their cue lists, which stay
  as they are now (cue points set since are kept); a .2EX that Analyse
  again added is taken away again; every row that names the file gets the
  old tempo and key of its library, the key by its name (a new export can
  give the kept key id to another key), and a library whose rows were
  renumbered by a new export keeps its tempo and key, which the log says;
  Engine's row its own analysis where Analyse again kept it (one Beat
  Grids & Waveforms kept is put back there). The track is then no longer Seabass's
  analysis in the ledger, and the kept copy is removed in the same save
  (Undo brings it back). Cue points that Analyse again moved with the grid
  can be moved back with it, reviewed per track like Analyse again's, the
  switch on by itself only where every move is under the same threshold.
  A track is left as it is, with the reason, when its audio file is not
  the size it was, when its rows name other analysis files than the ones
  its original was kept from (the original then stays kept; where
  Library Health put an accent right that DeviceLibrary can't take, Undo
  Last Save brings the way back), when its record is missing or
  damaged, or when its grid is neither the original nor one Seabass
  wrote: Seabass never writes over that; such a track is left out when
  the restore is prepared, under "Left as they are" with that reason, and
  never staged. The playlist menu's number counts what is kept by name
  alone, so it can include a track the restore then leaves out. Cue points follow the grid of their own
  library: where a library's grid goes back, the cue points Analyse
  again moved there go back, only where they are still exactly where it
  put them and never onto another cue; where Engine keeps the grid it
  has (the player's analysis kept is Copy Beat Grids', or none was
  kept), its cue points stay on it. The libraries may then hold
  different cue points, as they hold different grids, and the save's
  summary says which library went back, which stayed and why, and in
  each library whether the moved cue points went back, stayed because
  they are no longer where Analyse again put them, or stayed off the
  restored grid because they were not moved back: one note per outcome
  with the number of tracks, each track's in the log. With the switch
  on, a track whose cue points cannot go back (DeviceLibrary and Device
  Library Plus hold different ones, two rows of one library do, or an
  analysis file a row names cannot be read) is refused whole, nothing
  written and what is kept kept, and the summary says why and that
  restoring it with its switch off puts the grid back without them. The
  review already shows the first two on the track, its switch off and
  disabled. After a restore where Engine keeps the grid Copy Beat Grids'
  analysis is kept for, Engine's moved cue points do not follow a later
  Restore Engine's Analysis, and the summary says so. What is kept is removed only for what went
  back: the player's analysis kept by Copy Beat Grids, and its beat grid
  ledger line, stay for Restore Engine's Analysis. `seabass-cli kept-analysis` counts what
  is kept on a stick.

  **Restore one track** (added 2026-11-29), shown only with Experimental
  on: a track row's menu in Browse has "Restore original rekordbox
  analysis" where rekordbox's analysis of the track is kept by Analyse
  again, and "Restore original analysis" where, beside it, its record
  says Analyse again kept the player's analysis too and a kept Engine
  entry of the track is there (the restore then checks that entry is the
  one the record names); none where nothing of Analyse again's is kept. It stages the same change as the playlist's item for
  that one track (`restoreOriginalAnalysisOfTrack`, the same prepare,
  refusals and cue review) and opens the same dialog. A track whose Analyse again waits to
  be saved is left as it is, with that reason, as the playlist's restore
  leaves it. A restore that cannot start or is refused once prepared
  (nothing kept any more, a library that cannot be read, a save writing)
  opens the dialog saying why; so does a refusal of the playlist's
  restore, which used to go unseen. The dialog's review and Take back are
  that one restore's: what an earlier restore staged stays staged, and a
  track whose restore waits already (the same track again, a track of a
  playlist restored before, a playlist of a track restored before) is
  left as it was staged, its cue switch as chosen, which the dialog says;
  Take back is offered only for what the restore staged itself. The menu
  decides from the kept folders' names and records,
  listed once on a worker when Browse loads the stick and kept up to date
  by every save (a record is read again only when its size or time
  changed), so it never reads the stick when it opens. The
  playlist's item likewise says "Restore original rekordbox analysis (N
  tracks)" where none of its kept tracks has the player's analysis kept
  with it; with Experimental off it reads as it always did.

  What neither menu offers: the player's original analysis kept with no
  rekordbox original beside it. Analyse again keeps Engine's original of
  every Engine row it writes, but only names it in a rekordbox record,
  which exists only where it also kept rekordbox's; and both menus restore
  only from that record. So an Engine original kept by Copy Beat Grids, by
  Analyse again on a track whose rekordbox grid was Seabass's already, or
  by Analyse again on a stick without rekordbox's libraries, goes back only
  from Beat Grids & Waveforms' "Restore Engine's Analysis". That page needs
  both libraries on the stick (it pairs rekordbox's rows with Engine's): on
  an Engine-only stick nothing in Seabass puts back what Analyse again kept
  there. Whether Browse should, and how, is not decided.

  **The original beside the analysis now** (added 2026-11-29), shown only
  with Experimental on: the zoomed waveform opened from a track's details
  has, for a track with an original kept, a box beside its controls:
  "Seabass" (or "Now", where the stick does not record the grid in the
  library as one Seabass wrote, by the rule Restore goes by: the kept
  record, the analysis ledger, any other record; always for Engine),
  "Original
  (rekordbox)" or "Original (Engine)", and Both, the two stacked in step.
  rekordbox's original is the kept set of the analysis file the shown
  row names. An original that is kept but cannot be shown is in the box,
  switched off, with the reason: of the audio file before it changed (its
  size), of another Engine row, file or library (what Restore Engine's
  Analysis checks too), cannot be read, or the row names another analysis
  file than the one kept. An Engine original that Restore Engine's
  Analysis would leave as it is (the player analysed the row again since,
  or its grid, key or tempo was changed on the player; the same rule and
  words as that restore's) is shown, its entry saying it cannot go back
  and why; where that cannot be read, it says it is not known. One no
  rekordbox record names (Copy Beat Grids', or Analyse again's with
  nothing of rekordbox's kept) says it is not put back by Restore
  original analysis. The entry is a moment's view: the restore asks
  again. Device Library Plus rows have
  no such side: a OneLibrary row plays with no analysis read (the player
  reads rekordbox's and Engine's only), so there is nothing to set an
  original beside.
  The original is read on a worker from the kept bytes alone, through the
  readers the library's own analysis goes through (`OriginalAnalysisView`:
  rekordbox's kept .DAT, .EXT and .2EX served from memory, Engine's kept
  beatData and trackData through libdjinterop's decoders), so it is drawn
  as it was drawn before Analyse again; nothing is written. It is a view
  of the same track: choosing it loads nothing, the player plays on, and
  the zoom and place stay. Engine's zoomed waveform is made from the
  audio file, so Engine's original differs in its grid alone.

  Free Up Space lists what is kept, with its size: per track about 235 kB
  for rekordbox's (measured on a rekordbox 7 collection, median; up to
  about 320 kB) and 2 to 8 kB for Engine's. Removing it deletes the grids
  and waveforms rekordbox or the player made for those tracks for good;
  Seabass's analysis stays and the tracks play as they do now, but
  Restore original analysis (and, for the player's, Restore Engine's
  Analysis) is no longer possible for them. What is kept for tracks not
  on the stick under that name any more is listed apart, unticked like
  the rest: deleting is always the person's choice.

  **The analysis ledger** (added 2026-11-26): after a save that wrote an
  analysis of Seabass's, by the import or by Analyse again, the stick's
  `Seabass/analysis.tsv.gz` records for each track which revisions of the
  analyser made it, from which file and with which tempo range, and the
  grid each library was left with. A later Seabass can tell from it a
  track an older analyser made, which it may improve, from one whose grid
  was changed since by hand or on a player, which it leaves alone. A save
  that goes back, and Undo Last Save, leave the ledger as it was.

  Since format 2 (2026-11-30) it also keeps what Seabass said of a track
  whose audio file was damaged (analysed from the part that could be
  read), which the track's details show. Restore original analysis
  keeps it where a library still holds Seabass's grid of that track, and
  takes it away with the entry where none does. A ledger of format 1,
  written by development builds only, is treated as damaged like any other
  format: the next save that records an analysis moves it aside and starts
  a new one, so the tracks it listed are no longer known as Seabass's.

  Since format 3 (2026-12-08) it also keeps the two analysis settings a
  track was analysed with. It stays format 2 until a track was analysed
  with one of them on; a Seabass from before that takes a format 3 ledger
  for damaged.

  Verified with this app's own readers and, for export.pdb's rows, byte
  for byte against rekordbox's (`pdb_row_encoding_test`,
  `import_track_change_test`, `track_import_controller_test`); no player
  has loaded an imported or analysed-again track. Promote once one has on
  each family (XDJ-RX2, OMNIS-DUO, Prime 4), with the grid on the beat and
  the waveform drawn, and rekordbox has opened the stick. Still owed
  besides: a WAV's file type measured from a rekordbox export (11 is the
  published number), and cues moved by Analyse again checked on a player.

- **Create Libraries** (added 2026-12-26, #367) — empty libraries on a
  stick that has none: DeviceLibrary (export.pdb), OneLibrary
  (exportLibrary.db, only together with DeviceLibrary) and Engine 1.x,
  2.x or 3.x, so that Track import can fill a stick rekordbox never
  exported to. `infrastructure::local::createEmptyLibraries` makes them in
  a folder on this computer, copies each beside its place on the stick and
  renames it there. Refused on a stick with any library, or with a
  `PIONEER/rekordbox` or `Engine Library` folder that holds files. No
  backup and no Undo: nothing that was on the stick is changed. Without
  My Tag rows, exportExt.pdb and the players' settings files. Music that
  is on the stick already is not taken into them: dragged from the stick
  onto Browse it is, without a copy (#494). Still owed: a Pioneer
  DJ, an AlphaTheta and a Denon player each load such a stick, empty and
  after an import, and the Denon player offers no import.

- **Update Backup Stick** (added 2026-12-27, #348) — what a stick has
  otherwise than the stick it is backed up on: tracks, playlists, cue
  points, beat grids and waveforms, ratings, comments and genres, in each
  library both have. A title, artist, album or key that differs is shown
  too, as one an update cannot bring in line yet; track colours, cover art,
  years and play counts are not compared. It reads the two sticks whole and
  changes no track, playlist or library on either: the lengths and sample
  rates it measures go into Seabass's own cache on each stick, as with
  every scan. There is no Save yet. Which stick a difference comes from it
  can only tell once an update has left its note on the backup stick, so
  until then it asks about most. A track whose file is missing, or whose
  name two files share, is named and not compared; of a playlist with
  streaming tracks the rest is compared. The order of the playlists among
  each other is not compared at all. Still owed: the update itself.

- **Save as FLAC** (added 2026-11-26 as "Keep this recording", #147, Own
  Recordings step 3) — on Clean Up Recordings, a WAV the DJ hardware
  recorded onto the stick becomes a FLAC with artist, track name, album,
  genre, year and a front cover in a folder on this computer ("Save as
  FLAC..." on the row, a form, then the passive progress strip: encoding,
  checking, tags and cover, saving, with Cancel and a queue). Browse's
  Own Recordings row (2026-11-27) offers it on a recording's menu too,
  with the same form (`KeepRecordingForm.qml`), the same strip
  (`KeepRecordingProgress.qml`, in the sidebar) and the same controller,
  and the row says how its save fares as the Recordings page's does; the
  menu's other entry, "Show on the Recordings page", opens Clean Up
  Recordings at that recording, where deleting stays. `KeepRecordingController` runs
  `application::keepRecording` on a worker with the Qt Multimedia encoder
  (the FLAC decoded again and compared with the WAV sample for sample),
  the QImage cover preparer and the TagLib tag writer. The FLAC is encoded
  to a temporary file, checked, tagged in place and checked again (tags,
  cover, STREAMINFO and the audio frames byte for byte), and only then
  given its name by a rename that never replaces: nothing under the
  target's name is ever replaced; a failure or a cancel before that leaves
  no file in the folder, a cancel after it keeps the FLAC; the recording
  on the stick is only read and never deleted here. A recording whose WAV header was not completed (a data size of 0
  or 0xFFFFFFFF in a plain RIFF, or more than the file holds) is marked
  on its row with the length the file holds, and the length the header
  declares where it declares one, and saved as every whole frame the file
  holds, the WAV never repaired; the form says how much is missing and
  what is kept, and the button is the consent. A plain RIFF over 4 GB without a size is such a recording; a
  declared length over 100 hours (or an RF64 one over a thousand times
  what the file holds) is said to be not usable rather than printed. A header that declares less than the file holds, or a finished
  file followed by more than a second of zero bytes or bytes it does not
  know, is refused with both lengths; RF64 takes its size from ds64 only.
  A WAV's header is read for this only with Experimental on: then the
  listing opens each WAV (its header, the chunks after the audio, and at
  most a second of audio's worth of zero bytes after it) for the rows'
  header states, and lengths are cut to whole seconds as the texts of a
  kept job count them. With Experimental off the page is the released one:
  no header is read, the rows say nothing of one, the length is rounded to
  the nearest second, and nothing is offered to save. The keep controller
  lives with the window, not the page: the work goes on when the page is
  left and its strip is there again when the page is opened again; taking
  out the stick a recording being kept (or waiting) is on cancels the work.
  While a recording is read, its stick's direct-write hold is held shared
  (#231): a format, a restore or a delete on that stick is refused, and so
  is deleting or compacting its backup; a Save and a backup of the stick
  are not. A job whose stick is busy waits for it, and another stick's
  jobs go ahead of it.
  Leftover temporary files (`*.seabass-encode-tmp`) older than a day are
  swept from the target folder at the start of a job. A file a job leaves
  in the folder (a temporary file that could not be removed, or a second
  name of a kept FLAC that a rename through a hard link left) is named in
  the strip with its path. Verified with synthetic WAVs
  (`keep_recording_test`, `keep_recording_controller_test`,
  `recording_encoder_test`, `recording_tag_writer_test`,
  `local_keep_recording_files_test`); no real recording has been kept
  yet. Promote once Sebastian has kept real recordings of each kind
  (Engine OS 16 and 24 bit, an unfinished one, a Pioneer REC file)
  and a Bluesound player has shown the cover. "Add to the library" on a
  recording's menu in Browse (2026-11-27) imports the FLAC Save as FLAC
  made, while it is there as it was saved (its size and time; never the
  WAV), through the track import into the stick playlist "Own
  Recordings", at its top; a playlist of that name already on the stick
  is that playlist. One rule for every way into it (Add to the library,
  files dropped, a track dragged onto the row or added from its menu's
  "Add to"): the save that puts tracks into it first makes it in every
  library that lacks it (none, some or all, whichever library Browse
  shows), then the tracks go into it in all of them
  (`ImportPlaylist::createWhereMissing`,
  `PlaylistEditController::addToPlaylistMakingItWhereMissing`, which
  stages the create and the add from one lookup, or neither). Refused
  before anything is staged, saying why: a folder of that name in a
  library (in Engine, a playlist holding others: Browse's ordinary add
  writes into one, but whether a player lists its tracks is not known), a
  name a library holds twice, a staged delete or a staged rename from or
  to that name, tracks staged into it before into the libraries that had
  it then only (with Experimental off, say: made now, the others would
  lack them); and, while it waits to be made where some library has it
  already, a rename or a delete of it (either would reach only the
  libraries that have it), also one asked while an add's lookup still
  runs. A plain add into it while the import waits to make it is refused
  too, and one after the create is staged goes by the row's rule, also
  over a restart. An add not made ("Don't add", or taken back) takes the
  create made for it back when nothing else waits for the playlist. A
  second add before Save joins
  the import that waits and goes on top of it: the newest added first,
  the files of the waiting import after it, at the waiting batch's
  place; files put at another place are refused until Save. While a
  track dragged onto the row waits to make the playlist, Add to the
  library and files dropped wait for Save and say so (an import is
  checked against the stick as it is, so it cannot join playlist edits);
  while an import waits to make it, a dragged track waits likewise.
  Browse's fixed row Own Recordings is then that playlist: its tracks as
  any playlist's (staged ones before Save included), the recordings
  after them, the playlist not listed a second time; a WAV whose FLAC is
  in it (as long to the sample at the same rate, or for an unfinished
  WAV as the whole frames it holds, which is what Save as FLAC
  keeps) is marked "In the library as FLAC" and offers no
  second add, nor does one whose FLAC waits in the import. A track taken
  out of the row leaves the playlist only. The row has no playlist menu
  (no rename, no delete): its menu takes back what waits for its
  playlist ("Don't create this playlist", "Don't import the tracks",
  "Keep this playlist" for a delete staged with Experimental off, "Keep
  the name" for a rename), and shows a staged delete as the playlist's
  row would, taking nothing in and saying why. A folder of that name is
  not the row's playlist. Its summary is the playlist's. Staged edits
  kept over a restart are staged again by the same rule; a create the
  stick no longer needs counts as kept. Verified on a scratch
  stick through Save in all three libraries, with the playlist in some
  libraries only, both ways round (`tst_OwnRecordings`). Still owed: Free Up Space
  naming a recording that is in the library as FLAC, and Windows and
  macOS.

- **Moved files: Point Library at File** (added 2026-11-19, #103) — the
  second repair on Library Health's Moved files page (`MovedFilesPage.qml`,
  `RelinkMovedFileChange`): every catalog's row for a track whose file
  moved on the stick is pointed at the file where it is now, instead of
  the file being moved back. Engine and OneLibrary are plain updates;
  export.pdb is rewritten in place, field by field, which is the least
  proven write path in Seabass, and it takes only a new path and file
  name of exactly the old lengths. Verified with this app's own readers
  and byte for byte through the generated parser
  (`moved_file_change_test`); no player has browsed a relinked track yet.
  Promote once one has, on a stick whose export.pdb was relinked. Moving
  the file back (repair A) writes no catalog and is not gated.

- **Beat grid and waveform conversion** (added 2026-11-19) — rekordbox's
  beat grid (PQTZ) and waveform preview (PWV6, or PWV4 for an export
  without a .2EX) converted into Engine's beat data, overview and
  overview file, written onto the stick's Engine tracks. Two ways in: the
  Beat Grids & Waveforms page (its card is `experimental: true`, the page
  carries the `ExperimentalBadge`), and the two Preferences switches
  "Copy beat grids/waveforms from rekordbox to Engine when syncing"
  (shown only with Experimental on), which Sync after Rekordbox Export
  and Sync Cue Points obey for the tracks they write to Engine and Create
  Engine Library for every track it creates. With Experimental off the
  switches do nothing anywhere, whatever is stored
  (`application::SyncAnalysisPolicy` reads both off); the stored choice
  comes back with it. It replaces analysis a Denon player made: before a
  row the player analysed changes, its own analysis is kept on the stick
  (`Seabass/engine-analysis/`) and "Restore Engine's Analysis" puts it
  back byte for byte; "Let the Player Analyse Again" hands a row back to
  the player, its analysis kept the same way first, and leaves a grid
  locked or moved on the player alone unless the box under it includes
  those. A grid locked or moved on the player is never replaced by a
  sync. A row the player has not analysed yet (a created one included)
  is completed all or nothing, so only with both parts. Measured: the
  conversion was calibrated on 192 tracks of one library against what a
  Prime 4 analysed itself, and a completed row's length is the sample
  count a Prime 4 stores (the container's count for FLAC, AIFF and M4A,
  an MP3's frames times 1152; testshark_t73). Never met hardware: a
  converted grid or waveform loaded and played on a player, a completed
  row the player then leaves alone (rather than analysing again), a
  library made by Create Engine Library with the conversion on, and
  Restore Engine's Analysis read back by a player. Before it graduates, a
  Denon player (Prime 4 or Prime GO+) must load converted tracks with the
  grid on the beat and the overview drawn, leave completed rows as they
  are, and take a restored row back as its own. The command line's
  `copy-beatgrids` (with `--waveforms` an experiment of its own) has no
  experimental gate, as the command line has none.

- **Matching: kicks alike and groove fit** (added 2026-11-29) — two
  helpers in the Matching panel for finding a track that mixes well with
  the picked one, both shown only with Experimental on and both still
  **needing testing** (shown only with Experimental on; the panel carries
  no badge or note of it). "Kick: Alike" sits on the Genre row and is one
  more filter: only tracks whose kick body (30 to 150 Hz) comes as late after
  its attack (2 to 8 kHz) as the picked track's, within 5 ms
  (`KickAlikeToleranceMs`), are kept; a row then says how many ms later
  or sooner. Kicks of one lag but different decay read a few
  ms apart (a fast rise is read later the slower it dies), so kicks alike
  are kicks of a like shape. "Sort: Groove" orders the candidates by how
  their groove fits the picked track's: the same swing in the upper
  bands (away from the kick's click, which every four on the floor
  pair shares), and the bass (30 to 70 Hz) where the picked track's is not
  (`musicanalyze::experimental::grooveFit`). Each track's own kick is left out of that
  bass comparison for as long as it rises in that band (measured per
  track, the first burst after the attack, never more than 150 ms; the
  wider of the two tracks; only the beat itself where that band is led
  by a bass note rather than the kick, half a beat where it could not
  be measured); a track with little bass away from its kicks
  has none to compare, and the score is its swing alone. A three-step
  mark (weak, fair, strong) says the score, its tooltip in words what was
  found. The steps are the thirds of the score's spread between random
  pairs of the lab's tracks within 6 % tempo (0.51 and 0.78):
  a guess, like every threshold here. The order is decided mostly by the
  "low end apart" term: on 714 held back tracks, of a track's ten best
  partners by score one is among its ten best by swing alone, and nobody
  has yet listened to whether that mixes better. The thirds are those of
  one collection of one kind of music: on mixed music 83 to 87 % of
  pairs read weak. Tracks without a measure come after
  those with one, in the usual order; so does a track with too little
  above its kick and bass to compare a swing (or against an anchor with
  too little), whose row says so instead of a mark. Known limits: bass
  above about 70 Hz falls in a band the comparison does not look at; a
  sub ducked by every kick in both tracks reads as bass in the same place
  (which it is); each track's bass share counts its kick too, so a loud
  kick hides quiet bass; the step before the beat is all that is left
  out before it (1.5 steps, 20 ms or more up to 187 BPM); a kick whose
  burst in the lowest band tops later than 105 ms is taken for a bass
  note (none of 51 trap, hip-hop and halftime tracks did); the test for
  audio with no beat is weak (a held chord that swells is measured);
  music without drums is measured, not refused, and does not come out as
  a steady kick; a beat grid half a beat out is refused ("its beat grid
  does not fit its audio") where its on-beat ratio reads under 0.8 (the
  rises from 70 to 1500 Hz near the beats against near the half beats;
  kept with every measure either way, #177). On tracks the measure was
  not tuned on, no grid two analysers agree on read under 0.8 (1,024
  tracks of five sets), of a collection's 714 tracks held back only the
  22 whose two grids lie half a beat apart did, and of 126 grids heard
  as right on hard, varied music 3 did; still, about 1 in 10 grids half
  a beat out of this kind reads over the cut and is measured without
  notice (a wrong lag, a turned picture), a kick with nothing between 70
  and 1500 Hz under hats with a partial there can read off the beat on
  its own grid, and grids that move or have another tempo were not
  tried; swing
  among tracks of one kind keeps a floor of about 0.7 after the click is
  left out; and the check that the stick is the one read runs as a pass
  starts, not before each save.

  Both read measures the panel's "Listen (N min)" button takes (next to "Kick: Alike" on the Genre row; "Listen again" in the warning colour after a failed pass): a
  pass (`MixFitController`) that reads the tracks' beat grids from their
  library, a batch at a time, decodes each track that has one, measures
  it on that grid (`lib/musicanalyze`, mix.hpp) and keeps the result on
  the stick (`Seabass/caches/mix.jsonl`). Before it starts the button's tooltip says
  how many tracks are done and about how long the rest takes (2.6 s a track with one job, about half that
  with the three jobs it runs at most; more did not help) and that the
  stick is taken for that time; the shared progress panel, while it
  runs, adds that playback stops after the current track, that closing
  the window asks whether to cancel listening, and that with rekordbox or
  Engine DJ running a second warning appears, which can be ignored for a
  listen pass. It is a stick operation like a
  restore: it does not start beside another write to a stick, nor on a
  stick known to be another than the one read (where either has no
  strong id, that check gives way); it holds the stick's direct-write hold
  for its whole run, which keeps other processes off the stick (a second
  Seabass, the command line) through the edit lock, and inside Seabass
  every other write of that stick, a Save included; a recording being
  saved as FLAC goes on beside it. It runs in a modal dialog with progress
  and a Cancel that lets the tracks in hand finish (Escape and a click
  outside do not close it). It reads audio and analysis files and
  writes that one cache, at most once a minute and at its end, each save
  under the stick write lock for its own write. A save that fails, a
  pulled stick (after which nothing more is written; a stick whose mount
  folder stayed behind, empty, counts as pulled) or a library whose
  grids cannot be read (an Engine library without its database included)
  stops it with a sentence. A track whose library has no grid is not
  measured, and is counted and said as such, as is one that could not be
  read (its grid or its audio). Some 20 MB a minute of audio for each
  track in hand at its peak is held back from the shared memory gate
  before the track starts, for 30 minutes where its length is unknown.
  Measured on a 16 thread machine at 8 jobs: 17.3 minutes for 2,832
  tracks, and 45 MB and 18.1 MB a minute of audio for each track.
  Nothing is read of the cache until the panel is shown with
  Experimental on. A browsed backup is not listened to. With
  Experimental off the panel asks and shows exactly what it did before.

  Measured, not listened to: on 751 tracks of a private collection the
  kick's lag was steady through the track on 390 (lags from 20 to 76
  ms), and the groove fit separates random pairs widely; the port in the
  app gives the lab prototype's numbers (lag within 0.005 ms, every
  groove picture correlating above 0.99999 on 160 of those tracks; the
  app's stricter rules for a kick's body changed no track's steadiness
  there), and refuses none of the 751 tracks' own grids. **Neither has
  been listening-tested: nobody has yet confirmed that a high score
  sounds like a good mix.** Promote once a blind listening test says the
  picks of each beat chance: pairs the filter keeps and pairs ranked
  strong against pairs drawn at random from the same key and tempo,
  judged without knowing which is which.

  The order by groove fit is built and tested but switched off: the
  panel offers no "Sort:" choice, rows carry no groove mark, and the list
  is always in key and tempo order (the listen pass still measures and
  keeps the groove pictures). On ten pairs listened to for which mix is
  cleaner in the low end, the one the groove fit calls "apart" was chosen
  4 times, the one it calls "together" 4 times, and 2 had no difference:
  no clear winner. That is on top of the held back finding above that
  the order rests mostly on the low term. More listening that shows a
  winner turns it on, with the one switch `grooveOrderOffered` in
  MatchingPage.qml; its tests already run with it on.

## Graduated to stable

- **Create Engine Library** (added 2026-08-30, graduated 2026-11-19, on
  Sebastian's call) — builds a brand-new Engine Library database from
  scratch out of an existing rekordbox export, for a stick/SD card that
  has never been prepared for Engine OS hardware. The first feature in
  this app that fabricates an entire new database rather than modifying
  one Engine itself already created. Carried over: title, artist, BPM,
  key, duration, bitrate, rating, comment, hot and memory cues, the
  playlists with their folders and order, and cover art (written the way
  Engine stores it, under `Artwork/`, since libdjinterop's own album_art
  API is unfinished). Every track is handed to the player unanalysed, as
  Engine's own rekordbox import hands them over, so the player analyses
  it on load; with both "Copy beat grids/waveforms from rekordbox to
  Engine" switches on in Preferences (experimental, see above) every
  track that can be completed gets rekordbox's grid and waveform instead.
  The card is in the Sync group of a writable stick without an Engine
  Library (`StickToolCards.qml`, `showCreateEngine`). On hardware: the
  first round (2026-09-17, Prime 4) failed, the player calling the
  library corrupt; the cause was libdjinterop's 3.0.2 Information row
  landing at id 2 and every track flagged analysed with nothing in it,
  both fixed in the creator. On 2026-11-08 a Prime 4 on current firmware
  took a created 3.x (schema 3.0.2) library, analysed every track on load
  and played the cues; 3.x has been the default generation since.
  `libdjinterop_engine_library_creator_test` reads a created library
  back at all three generations (and checks the Information row at
  each); `tools/make_engine_library.cpp` builds one headless. Still owed:
  a created 1.x or 2.x library on hardware (no unit on Engine Prime 1.x
  or Engine OS 2.x has seen one), a 3.x one on a Prime GO+ or any unit
  but the Prime 4, and a created library with the beat grid and waveform
  copy on (owed under that feature above).

- **Browse playlist editing** (added 2026-10-05, graduated 2026-11-19,
  on Sebastian's call) — in Browse Library: creating, renaming and
  deleting a playlist (the sidebar's last row and a playlist's menu),
  adding a track to a playlist ("Add to" in a row's menu), taking one out
  ("Remove from" the playlist shown), dragging a track onto a playlist,
  and dragging one within the playlist shown to reorder it
  (`ScanPage.qml`, `PlaylistEditController`, `PlaylistListView`,
  `TrackDragItem`, `PlaylistDropGap`). The Matching panel's results have
  the same row menu and drag. Every edit is staged into the stick's edit
  session, shown at once (greyed and italic) and written by Save into
  every library on the stick that has the playlist; a staged batch
  survives a crash (`docs/edit-mode-and-cancel.md`). The QML tests in
  `tst_ScanPage` and `tst_ScanPageTracks` run with the setting off. Still
  owed: nothing in the docs or tests records a player (Pioneer or Denon)
  loading a playlist Seabass created, renamed, reordered or changed; that check on each.

- **Anonymize Library** (graduated 2026-11-19, on Sebastian's call) —
  writes a de-identified copy of a stick's rekordbox and Engine libraries
  into one zip on this computer, for the project's test fixture or for a
  bug report (`AnonymizeLibraryPage.qml`, the same code as
  `seabass-cli anonymize`, which never had a gate). A maintainer tool,
  not a per-stick card: "Export Anonymized Library for Testing…" at the
  end of Preferences → System, under the experimental toggle, in
  every build (the section used to be compiled out with the toggle).
  Still owed: nothing records the page itself run against a real stick;
  the committed fixture (`tests/fixtures/anonymized_library/`) was made
  with `seabass-cli anonymize`.

All of the following graduated together on 2026-09-17, on Sebastian's call: the
write paths they add have been exercised on real sticks through this
project's live tests and everyday use, and keeping them behind a setting
was hiding work that is done. Create Engine Library stayed gated then,
because it fabricates a whole database and had never met real Denon
hardware; it graduated on 2026-11-19 (above).

- **USB Stick Performance** (added 2026-09-11, graduated 2026-09-17) — its
  own page from the stick's card grid: reads real files on the stick the
  three ways a DJ player reads it (streaming, 4 KiB random reads, small
  analysis-file opens), turns that into a DJ Workload Score with a verdict
  per player generation, and offers an optional write test that writes
  throwaway files into a hidden `.seabass-write-test` folder and removes
  them again, and a "Check for Wear" that reads every file once and
  reports unreadable and abnormally slow ones. Every measurement is
  appended to `~/Seabass/metadata/stick-performance-history.tsv` (this
  computer, never the stick; twenty lines per stick) so the page can say
  whether a stick is getting slower. The read measurements are harmless;
  the write test is a write path. It has run once on real hardware (a 32
  GB exFAT stick on a USB 2.0 port, Linux, 2026-09-11, via
  `stick_performance_live_test` with `SEABASS_LIVE_STICK` and
  `SEABASS_LIVE_WRITE=1`): the scratch folder came and went, free space
  was unchanged. Still owed: a run on Windows, and the verdict thresholds
  checked against at least one known-slow stick. Replaced the read-speed
  benchmark and its history table that Library Statistics used to carry.

- **Format USB Stick** (added 2026-09-05, graduated 2026-09-17) — erases
  and reformats a removable drive as FAT32 or exFAT (always MBR), for a
  stick that's never been prepared for CDJ/XDJ/Engine OS hardware, or one
  being reused. The only feature so far that can destroy an entire drive
  outright, not just modify or consolidate library data on one: layered
  with its own extra safety net beyond the experimental gate itself (a
  must-dismiss warning popup when the selected drive already has a
  recognized DJ library, a red "Data will be lost" badge for any non-blank
  drive, no drive preselected by default, and a final confirm dialog
  naming the exact drive/path with a type-to-confirm gate). The actual
  destructive call (udisks2's CreatePartitionAndFormat on Linux,
  PowerShell's Format-Volume on Windows) is unverified against real
  hardware on either platform: `linux_usb_formatter.cpp` flags this in its
  own comment, and there's no Windows machine in this dev environment to
  exercise `windows_usb_formatter.cpp` at all. Still owed on both
  platforms: a format confirmed against real hardware.

- **Backup USB Stick: create / update from another stick** (added
  2026-09-06, graduated 2026-09-17) — with two sticks inserted, an empty
  one gets a "Create Backup USB Stick" card naming the stick to copy from,
  and a stick that holds an older copy of the same library gets an "Update
  from <X>" card, where X is the newest copy: another mounted stick, or
  the disk backup. Copies are chained, never direct: an incremental full
  stick backup of the source into its own archive, then a restore of that
  archive onto the target (`application::CloneStick`,
  `CloneStickPage.qml`, pushed from `StickListPage.qml`; the disk-backup
  case reuses the restore page). The advice comes from `adviseStickBackup`
  seeing every mounted stick as a peer: same library by content
  fingerprint, in sync by database fingerprint, ordered by the catalog's
  mtime. Still owed: the live checks in `docs/stick-backup-plan.md`
  ("Stick-to-stick clone").

- **Stick Restore and Update** (added 2026-09-05, as the restore half of
  Full Stick Backup and Restore; graduated 2026-09-17) — restores a full
  stick backup onto the same stick or a fresh one, and brings a stick up
  to date from its backup or another mounted stick. Once-gated surfaces: the
  "Restore a Stick Backup" tool button on `StickListPage.qml`'s header
  (top-level, like Format USB Stick, because the target is often a blank
  replacement drive), the restore/clone card on each stick, and "Update
  Stick" in the home's Backup group (`common/StickToolCards.qml`). Design: `docs/stick-backup-plan.md`. It
  overwrites files on a stick, so it keeps its own confirmations. Still
  owed: a restore onto a fresh exFAT stick that Engine DJ or a player then
  reads without complaint.

- **Matching** (added 2026-09-04, graduated 2026-09-17, PREVIEW badge
  removed 2026-11-19 on Sebastian's call) — a panel on the Library page
  (`MatchingPage.qml`) that finds tracks compatible in key
  (Camelot-wheel Harmonic/Nearby matching, or Ignore Key), BPM and
  rating with whichever Browse row you've marked as the one you're
  editing, scoped to This Playlist, to help build out a playlist around
  it. It was never an `ActionCard`: the panel and the playlist drawer are
  the Library page's own layout. It wore a `PREVIEW` badge because its
  Before/After buttons and row reorder arrows only reported "preview, not
  saved". Those controls are gone (2026-10-16, with Browse's playlist
  editing): a result now has Browse's row menu ("Add to", and "Remove
  from" when it is in the playlist shown) and drags onto a playlist like
  a Browse row, all staged into the edit session and written by Save, so
  the panel writes for real through Browse playlist editing (above).
  Placing a result at a position, as Before/After meant to, is done by
  dragging it into the playlist shown. Still not there: the Genre filter
  is a disabled "Genre: Ignore" button ("Genre isn't read from your
  library yet"; `domain::Track` has no genre field), and the hint under
  the panel's title before a track is picked still reads "Search This
  Playlist, then Before/After the track you're editing in Browse",
  naming buttons that no longer exist.

- **Full Stick Backup** (added 2026-09-05, graduated 2026-09-17) — backs a
  whole stick up into one browsable `.zip` on this computer
  (`~/Seabass Backups/<label>.zip`, changeable in App Settings, whose
  backup-folder section graduated with it) and keeps it current
  incrementally, in the ZIP64/STORE format with a manifest and a
  crash-safe append-only update protocol (`docs/stick-backup-plan.md`).
  The pages kept their EXPERIMENTAL pill after the setting stopped
  gating them (the Restore section of `StickBackupPage.qml`, the headers
  of `RestoreStickBackupPage.qml` and `CloneStickPage.qml`) until
  2026-09-25; the QML tests now check each of them carries none.

- **Library Health** (added 2026-08-29, graduated 2026-08-30) —
  cross-catalog consistency scan/repair, plus the 0:00-junk-memory-cue
  cleanup.

- **Stick Statistics** (added 2026-08-29, graduated 2026-08-30) —
  filesystem/hardware info, per-catalog library stats, and a
  Filelight-style disk usage breakdown. Its read-speed benchmark moved to
  USB Stick Performance on 2026-09-11.
