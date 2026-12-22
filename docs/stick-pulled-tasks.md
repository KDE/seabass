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
| Save staged edits (`LibraryEditSession`) | yes | A while waiting for a read (#229 carries on); B once a change has written | A done in #229. Dialog self-close: slice 1 (this change). B: later |
| Backup stick (`backup_stick`) | no, writes the archive | R for the stick; the archive write is B on the backup side | provisional |
| Restore stick backup (`restore_stick_backup`) | yes, bulk | A before the first file is written, B after | provisional |
| Format USB stick (`format_usb_stick`) | yes | B always once started; never auto-continue a format | provisional |
| Clone stick (`clone_stick`) | yes, target | A before first write, B after (the archive on either stick counts as written) | A done. B done (S4): "Carry On" plans the copy again; nothing is copied until the user starts it |
| Clean up recordings (`clean_up_recordings`) | yes, deletes | A before first delete, B after | A done. B done (S4): "Carry On" lists the stick again and ticks what is left of the choice; nothing goes until the user deletes |
| Keep recording (`keep_recording`) | no: reads the recording, the FLAC goes to a folder off the stick | A: a job that failed with nothing left in its folder, or that the window stopped when it heard the pull first (`stickPulledFor`), and the jobs behind it that found the stick gone | A done (S3c). Kept, or cancelled by the user (even after the pull was heard first), never runs again. Each job runs again at most once. Any job that starts before the rerun (another stick's, or one kept by hand) drops the jobs put aside |
| Create Engine library (`EngineLibraryCreator`) | yes | A before the database copy starts (`copyBegan`), B after | A done (S3c). A summary still open closes when the run starts again. B: back with problems says so (S4); its "Carry On" is S4b, as a part-made library is refused by the create |
| Anonymize library, sync libraries, onelibrary sync, carry cues, consolidate cues, copy beat grids, fill durations/file sizes, collapse catalog rows, archive rewrite | yes, catalog | A before first write, B after | provisional |
| Compact, vacuum, open, advise, manage stick backups | backup archive only | R for the stick | provisional |
| Scan library, find unreferenced files, unreferenced tracks, measure duplicate cue shifts, plan/summarize engine update, real file sizes, export rekordbox XML | no | R | provisional |
| Mix fit, analysis files, library consistency, damaged audio view, original analysis | no (caches only) | R; they already note `stickGone` | provisional |

## Consistency check before anything carries on (later slice)

Bounded and quick: filesystem dirty flag, SQLite `quick_check` on the
databases the task writes, `export.pdb` and the ANLZ files it touches parse,
leftover Seabass temp files noticed. Clean: carry on. Anything off: say what
was found and offer Check and Repair or the backup. #229 already does this for
the save waiting on a background read and is the one to reuse.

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

## Slice 1 behaviour

`EditSessionRegistry::onStickReturned` closes the stick-removed notice by
itself, and emits `stickReturnedQuietly(label)` for a short toast, only when
all hold: the session is the one the notice is for, the identity is
`"hardware"` (the only strong identity; `"filesystem"`, `"uuid"` and empty
keep asking), the stick is back at the same place, and the session is not
writing. A session that is writing keeps the notice, as that is class B.
