<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Stick pulled and put back (#232): every task and its class

Inventory made from `src/application/use_cases` and the GUI controllers that
listen for `stickRemoved` / `stickGone`. Classes follow the ticket:

- **A, never started writing**: carries on by itself when the same stick
  returns with a strong identity, after the bounded consistency check.
- **B, had started writing**: ends with its recovery message and offers
  "Carry on" (re-read, plan again), after the same check.
- **R**: read only, nothing to carry on (the page's own "stick gone" dialog
  already closes when the stick returns).

"Provisional" means the class comes from the use case's name and shape and
must be confirmed against the code in the slice that wires that task.

| Task (use case) | Writes to the stick | Class | State |
| --- | --- | --- | --- |
| Save staged edits (`LibraryEditSession`) | yes | A while waiting for a read (#229 carries on); B once a change has written | A done in #229. Dialog self-close: slice 1. B (S5): offered only for a save this session saw cut off with its rollback failed, on a stick known by a strong id (`m_cutOff`); a pull is not required, so a write error or a full stick counts the same, and the cause may still hold (then the restore or the re-save fails and says so). Every Save asks first: the Save button, Ctrl+S, the unsaved-changes dialog and the banner's Carry On through the page's question, the quit dialog through `saveAll(true)` with the question's text. A save nobody asked (`saveInBackground` outside that question, the rekordbox export sync baseline, a background import) is refused and writes nothing. Carry On first compares: the interrupted-save note must still name exactly that save's records (plus those this session kept), and every file the save touched must match the stamp (size, time, first bytes) Seabass took when it last wrote it; otherwise nothing is written and the message names the files. Then it puts back that save's part only (files it created are removed), checks the stick (`stickProblemsBeforeCarryingOn`) and saves what is staged. The check is integrity, not agreement between the formats: agreement comes from the restore putting every touched file back byte for byte (tested), so the formats are as they were before the save. Limits: a file Seabass had no stamp for is listed in the question; a stamp cannot see a same-size rewrite in the same second that leaves the first bytes alone; the stick locks are not held between the restore and the re-save. Any step that does not go leaves the changes staged and says why |
| Backup stick (`backup_stick`) | no, writes the archive | A while the archive is on this computer; B while it is on a stick (the backed-up one or another) | Done (S6). A: once the very stick is back and checked, the backup runs again by itself, with a toast; it reads the stick again and takes its hold again, so a swapped stick is still refused. Back while the page runs something else (Verify, Compact, Delete), nothing starts by itself: Carry On is offered once the page is idle, and Verify finding damage, Delete, Compact or Stop drop it; Carry On refuses when the archive changed since it was offered. With its page closed, nothing runs again: StickJobs drops the wait and says so on the job's line. The archive on another listed stick counts as a stick written to (B). B: "Carry On" reads the stick again and shows what the next backup does; nothing is written until Back Up Now. A half written archive is the backup's own journal's to roll back or keep, as after any break. Only a run that broke off (KeptPartial, Failed) waits; one the user stopped, one refused or one that finished does not. Another stick on the page drops it |
| Restore stick backup (`restore_stick_backup`) | yes, bulk | B after any pull, before the first write or after it | Done (S6b). A restore never runs again by itself; only one the user cancelled leaves nothing waiting. Once the very stick is back (same strong id, and the same library id unless the restore may replace the library), Seabass checks it and offers Carry On: a stick mounted read-only gets no offer, also when a catalog is missing; a catalog that cannot be read still gets one, with advice to run Check and Repair afterwards. Closing the report keeps the wait and the offer; picking another backup or drive, or leaving the page, drops them. Carry On refuses when the archive changed since the restore stopped, when another backup is picked, or when the drive at the mount is not the stick the restore stopped on. Refused because another task holds the stick, it keeps the offer, and its retry is still a Carry On. Files a player changed since the restore wrote them (stamped per library; a cut Carry On keeps the first run's stamps) are listed first, and the restore goes on only if the user agrees; a stick that does not answer that look within 60 seconds is asked about the same way. Carry On restores again over the whole stick, so every file ends up as in the backup (tested byte for byte); in Exact, files put on the stick after the restore stopped stay and are named. A pull heard only after the run ended still counts when reads of the archive or writes to the stick failed. A Carry On cut again before it wrote anything says the stick is still only partly restored. An archive on another stick counts as written to. With the page closed, StickJobs drops the wait and says so. A restore that did not finish is noted on the computer (`unfinished-restores.json`, by strong id): the Restore page and the stick's card say so, and Back Up and Clone ask before copying a half-restored stick; a finished restore, a finished clone onto it, or formatting it forgets the note. Limit: a database caught during the cover step or while its stamps were taken is asked about as a player's change |
| Format USB stick (`format_usb_stick`) | yes | B always once the formatter has begun (`formatState` Begun, or Busy); never runs again by itself and offers no Carry On | Done (S7a). The page has no stick path, so no StickGoneDialog: the cut is seen when the formatter fails or throws. Once it had begun, the page says the drive is left half formatted and may not work until it is formatted again, names the disconnection only when the disk is no longer listed at all (`driveGone`), and keeps the formatter's own words otherwise. It drops the pick and the list and lists again, so the next Format needs a new pick: after a pull the stick may come back with no label or at another device. When udisks says the drive is busy at the wipe (a file manager or a player has it open), it may or may not have wiped it, so the page says the stick was busy and formatting stopped: if its files are still there nothing was changed, otherwise it is half formatted and can be picked again; the pick and the list are dropped as for a half format. A format refused before it began keeps its words and the pick. Apart from the busy case it promises nothing about the files. A finished format forgets the unfinished-restore record (S6b); a half format keeps it |
| Clone stick (`clone_stick`) | yes, target | A before first write, B after (the archive on either stick counts as written) | A done. B done (S4): "Carry On" plans the copy again; nothing is copied until the user starts it |
| Clean up recordings (`clean_up_recordings`) | yes, deletes | A before first delete, B after | A done. B done (S4): "Carry On" lists the stick again and ticks what is left of the choice; nothing goes until the user deletes |
| Keep recording (`keep_recording`) | no: reads the recording, the FLAC goes to a folder off the stick | A: a job that failed with nothing left in its folder, or that the window stopped when it heard the pull first (`stickPulledFor`), and the jobs behind it that found the stick gone | A done (S3c). Kept, or cancelled by the user (even after the pull was heard first), never runs again. Each job runs again at most once. Any job that starts before the rerun (another stick's, or one kept by hand) drops the jobs put aside |
| Create Engine library (`EngineLibraryCreator`) | yes | A before the database copy starts (`copyBegan`), B after | A done (S3c). A summary still open closes when the run starts again. B: back with problems says so (S4); B done (S4b): "Carry On" lists what the stopped copy left, and OK removes only that, then creates again |
| Create libraries (`createEmptyLibraries`) | yes | R | A pull leaves each library whole or not there, and leftovers of its own that the next creation removes (`empty_libraries_test`): the user creates again |
| Sync libraries, onelibrary sync, carry cues, consolidate cues, copy beat grids, metadata restore | yes, catalog, through `LibraryEditSession` | as the save (first row) | Their writes are staged edits, so the save row covers a pull (S5). A pull during their plan or scan reads like the read-only rows below. No class of their own (S7b) |
| Archive rewrite | backup archive only | R for the stick | Writes a temporary file and renames it into place, and removes the temporary file on a throw: a pull leaves the old archive whole (S7b) |
| Compact stick backup | backup archive only | R for the stick | Compacting puts its copy in place by one rename only once the copy is verified, so the drive holds the old or the new archive, whole either way; the leftover copy goes on the next run. Nothing to carry on. Done (S7c): a Compact that failed with the backup's folder gone says the drive was pulled out and that the backup on it is still whole (`compactionPulled`) |
| Vacuum, open, advise, manage stick backups | backup archive only | R for the stick | provisional, not traced yet |
| Anonymize library | no: reads the stick, writes one zip on this computer | R | A failed write leaves no zip (the zip writer removes an unfinished one). Moved here from the catalog writers (S7b). Its message stays as it is (S7c): the zip is on this computer, and the reader's words name what failed |
| Scan library, find unreferenced files, unreferenced tracks, measure duplicate cue shifts, plan/summarize engine update, real file sizes, export rekordbox XML | no | R | Nothing to put back. The scan says a pull (`readFailureMessage`); the others keep the reader's words. Done (S7c): Library Consistency, the duplicate scans, a manual merge's measure and Library Statistics go through `stickReadError`. Once the path the read was given is gone, any error says the stick was pulled out; with it there, a device error says the drive is failing and anything else keeps its words; a schema refusal is said as one. Whether the path is gone is asked in one place (`stickPathGone`) |
| Mix fit, analysis files, library consistency, damaged audio view, original analysis | no (caches only) | R; they already note `stickGone` | Nothing to put back; Library Consistency as the row above |

Fill durations, fill file sizes and collapse catalog rows are helpers that
work in memory for the tasks above and write nothing of their own, so they
have no row (S7b).

## Consistency check before anything carries on

`stickProblemsBeforeCarryingOn` (`src/gui/edit/carry_on_check.hpp`), the
check #229 made for the save waiting on a background read, runs before any
task runs again or offers Carry On: the filesystem mounted read-only (how the
system marks one it found damaged), a Seabass temporary
(`.tmp-seabass-write`) or a database `-journal` beside the catalogs,
`export.pdb` read through, and SQLite `quick_check` on `m.db` and
`exportLibrary.db`. Clean: carry on. Anything off: say what was found and
offer Check and Repair or the backup. The analysis files are checked change
by change by the write that touches them, which reads each first and refuses
one that does not parse. The filesystem's own dirty bit is not read: the
read-only mount is the sign the system acts on (decided for #232).

Before that check, the watch itself refuses a stick on which a catalog
(`export.pdb`, `exportLibrary.db`, `m.db`) that was there when the task
began is gone now: what would run again was planned for a stick with it.
A stick with nothing to read on it (the drive the backup archive goes to)
gets only the read-only mount check.

## Carry On (S4)

`PulledTaskRerun` waits for a task that had written the same way it waits for
one to run again, but without the five-minute limit, as nothing starts by
itself: once the very stick is back and checked clean it offers "Carry On"
(`carryOnOffered()`), and the page shows the button. Pressed, the task plans
again from a fresh read. Another pull of its stick, a new run or another stick
on the page withdraws the offer. Back with problems, either class, the page
says what the check found and points to Check and Repair or a backup; nothing
runs and nothing is offered. A run the user stopped, one refused or one that
succeeded waits for nothing.

Create Engine Library (S4b) cannot just plan again: the create refuses a
target where any of its files is already there, and the stopped copy may have
left some (a file cut by the pull, a removal that only looked done). So the
copy records every folder and file it made, as it makes it, with the bytes it
sent and the clock before the open and after the close
(`EngineLibraryCreationResult::madeOnTarget`). "Carry On" first checks the
stick is the one read (strong identity), then `findMadeOnTarget` lists what of
that record is still there; the page shows the list, and only OK removes it,
looked at once more in the worker under the write hold
(`removeMadeOnTarget`), right before the create runs again. Nothing is
removed, and the page says what is there, when anything differs: a file the
copy did not make inside a folder it made, a file bigger than the bytes sent,
a time outside the copy's window (two seconds of slack for FAT), a file now a
folder or the other way round, or a place that cannot be looked at. A file
that is shorter than sent is accepted: a pull cuts writes, and unflushed
bytes never arrive. A path that existed before the run is never in the record.
A folder has no time to check, so OK removes only paths the page showed: one
of the record that came back since the list was shown refuses it all. The
list is read in a worker, never on the GUI thread. The offer stays until the
run again has the write hold, so a lock held elsewhere at OK leaves it for
later. A refusal or a removal cut short keeps the record: the stick counts as
written, and coming back offers Carry On again, never a run by itself.

## Slice 1 behaviour

`EditSessionRegistry::onStickReturned` closes the stick-removed notice by
itself, and emits `stickReturnedQuietly(label)` for a short toast, only when
all hold: the session is the one the notice is for, the identity is
`"hardware"` (the only strong identity; `"filesystem"`, `"uuid"` and empty
keep asking), the stick is back at the same place, and the session is not
writing. A session that is writing keeps the notice, as that is class B.
