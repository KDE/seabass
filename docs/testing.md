<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Testing

## Running the test suite

```
ctest                 # the whole suite, integration included -- this is the one to run
ctest -L integration  # just the integration suite (real-scale, does real file I/O)
ctest -LE integration # everything except the integration suite (faster, covers less)
```

A bare `ctest` runs **every** registered test. A CTest label does not
exclude anything by itself; only an explicit `-LE` does. (This section
used to say the opposite -- that a bare `ctest` skipped the integration
suite -- which was wrong in the direction that makes you run work twice.)
The one test a default configure does not register is the storm lane,
which takes `-DSEABASS_STORM_TESTS=ON` (see "The storm").

### Between changes: the quick lane and the affected tests

The QML suite runs again under `org.kde.desktop`, under `org.kde.breeze` and
(a few files) under FluentWinUI3, and the storm has a desktop-style lane; those lanes carry the
extra label `extra_style` besides their own. They are 287 of 1,170 tests (19 Dec
2026). Before the Breeze lane they were about a third of the test time (4,700 of 13,200 s on mekka).

```
tools/test-quick.sh <build-dir> [ctest arguments]     # ctest -LE extra_style
tools/affected-tests.sh <build-dir> <base-ref>        # a ctest -R regex
tools/affected-tests.sh <build-dir> <base-ref> --run  # ... and runs it
```

`test-quick.sh` is the whole suite but for those lanes. The gate (mekka's
`gate.sh`) runs everything; `tools/suse-gate.sh` runs the quick lane unless
`SUSE_ALL_STYLES=1`. `ctest -N` of `-L extra_style` and `-LE extra_style` add
up to the full count, plus the three fixture tests ctest adds to any selection.

`affected-tests.sh` names the tests that `git diff <base-ref>` (commits and
uncommitted work) can affect, from what the build directory records: each
test's own objects' header dependencies (`ninja -t deps`), the files its
command and scripts name, and for QML tests the QML files that name the
changed file down the chain. A library object (seabass_core and the like) that
includes a changed header makes its own header changed in turn, so tests that
reach a changed file only through that library are found too (an
over-approximation). The tests that read the source tree at run time carry the
ctest label `lint` (`ctest -L lint`); they are added to every selection and
are the answer when only tools/ or tests/ files changed. A C++ file under
src/gui that no QML type's name maps to gets the whole quick lane. Without
`--run` the answer on stdout is always a ctest -R regex (for the whole quick
lane too); `-v` says on stderr which changed file chose each test. It does not
read MSVC builds (`.obj`, response files): on Windows the answer is always the
quick lane. It stops with an error when the build directory belongs to another
source tree. It needs a built build directory, and when unsure
it answers with the whole quick lane (a CMake file, a header most tests
include, a file no test knows). It is a shortcut for between changes, not a
replacement for the gate.

### The tests do not wait for the disk

On Linux `fsync()`, `fdatasync()`, `syncfs()` and `sync_file_range()` do
nothing in the tests: the kernel answers them with success
(`tests/no_syncs.c`, in the test programs only, never in the app). Waiting
for the disk was most of the suite's time, and what a sync adds, data that
survives a power cut, no test can see. Each such test says so on stderr,
and the configure says it once.

- `SEABASS_TESTS_REAL_SYNCS=1 ctest` gives every test its syncs back, with
  no new configure. `tools/pre-push-check.sh` does that for the whole suite.
- A test that checks syncing itself, the order of writes, a slow stick or a
  writing time is listed in `tests/real_syncs.txt` with its reason, and
  always syncs. `ctest -L real-syncs` runs those. `real_syncs_listed_test`
  fails for a test that names a sync and is not in the list.

### `ctest` does not build, and a green suite does not mean your tree is green

Nothing checks that the binaries `ctest` runs were built from the source
that is checked out. Switch branches, or build one target and run the
whole suite, and it will happily report on a mixture -- and the failure
looks exactly like a real one: same test name, same abort, reproducible
as often as you re-run it.

The guard is one number, and it is not "did the build succeed":

```
cmake --build .    # must report NOTHING to do -- "ninja: no work to do"
ctest              # only now does green mean anything
```

**A build at the tip that rebuilds zero targets, followed by a green
suite, is the only combination that says the suite ran against what is
checked out.** `cmake --build . && ctest` alone does not say it, because
`cmake --build . --target one_test && ctest` passes that test too: one
target current, everything else stale.

Both halves of this happened within an hour of it being written down.
One session checked out a branch with a deliberately failing test, built
it, switched back, and got a failure against a tree that no longer
contained the test. Another reported a suite total measured after
building a single target, with 148 targets stale behind it. The totals
turned out to be right both times, which is the point: there was no way
to know that from the run, and a wrong one would have looked identical.

The same family, worth knowing about because nothing warns you: the QML
suite can pick up a stale `tst_*.qml` sitting beside the binary, and a
suite total is a fact about one build directory at one moment (see *A
test count is not an invariant*, below).

And check what your shell actually gates on. `ctest | grep -E "passed|
failed" && git push` is not a gate -- `grep` succeeds whether it matched
"passed" or "failed", so the push always runs. Neither is
`git commit && git push`, which consults the tests not at all.

Nothing in the suite is allowed to pass without running. A missing test
dependency stops the **configure** with a message naming the package,
rather than quietly subtracting a target or turning a test into a skip:

| missing | you get |
|---|---|
| Qt6 | configure fails; `-DSEABASS_GUI=OFF` to build CLI + C++ tests only |
| Qt6 Test/QuickTest | configure fails; `-DSEABASS_TESTS=OFF` to build without any tests |
| python3 / unzip / 7z | configure fails; they are what `backup_archive_crossvalidation_test` checks our ZIP writer against |
| mkfs.fat / fsck.fat (dosfstools), on Linux | configure fails; `damage_filesystem_test` makes a FAT32 volume with one and has the other confirm the damage can be repaired. The volume committed under `tests/fixtures/fat32_volume` is damaged and compared either way |
| Boost.Filesystem | configure fails; libdjinterop's own suite needs it. `-DSEABASS_LIBDJINTEROP_TESTS=OFF` to build without those fourteen |

libdjinterop is built from a pinned checkout under `third_party/`, not
linked as a system package, and every Engine write goes through it -- so
its fourteen tests are coverage of code we ship and run alongside ours: a
bare `ctest` runs them with ours, so subtract fourteen for the count of
this project's own. The fourteen only changes when the pinned checkout
does.


`-DSEABASS_TESTS=OFF` is the only way to build without the suite, and it
is recorded in `CMakeCache.txt`, so skipping the tests is always someone's
stated choice rather than an accident of what happened to be installed.

Two tests need something the machine cannot be assumed to have, and both
are handled by *not registering* them unless you ask, never by passing
without checking anything:

- `stray_scan_live_test` needs a real stick: configure with
  `-DSEABASS_LIVE_STICK=/path/to/stick`. The binary is always built, so it
  cannot rot unnoticed; run without the variable it fails rather than
  reporting a scan that never happened.

Most of the suite is unit tests against small, synthetic, hand-built fixtures (a two-track `export.pdb`, a fresh `djinterop::engine::create_database()`, and so on) -- fast, and run by a bare `ctest`. One test, `anonymized_fixture_integration_test`, is tagged with the CTest label `integration` and runs the app's real use cases (`ScanLibrary`, `SyncLibraries`, `LibraryStatisticsCalculator`, `LibraryConsistencyChecker`, a real cue write) against `tests/fixtures/anonymized_library/` -- a committed, de-identified copy of a real ~1,400-track library. It's the only thing in this suite exercised at realistic scale and variety; run it before merging a larger change or cutting a release, not on every build. `tools/pre-push-check.sh` runs it with everything else, and CI runs it nightly; a push's CI lane does not (see `docs/ci.md`).

## The suite only sees what its platform can draw

The QML suite runs on a real display, one ctest entry per `tst_*.qml`
file (`seabass_qml_tests.tst_AboutPage` and so on, label `qml`;
`-DSEABASS_QML_TESTS=OFF` builds and registers none of it). Each is registered
under `xvfb-run`, with `QT_QPA_PLATFORM=xcb`, `QSG_RHI_BACKEND=opengl`
and `LIBGL_ALWAYS_SOFTWARE=1`, and on Linux a missing `xvfb-run` or
Qt6 ShaderTools stops the configure rather than quietly narrowing the
suite. It used to run under `QT_QPA_PLATFORM=offscreen`, and the reason
that changed is worth keeping, because it is not "offscreen missed a
bug".

Offscreen falls back to the software scene graph. There, every
`ShaderEffect` draws nothing at all, and every glyph is rasterised
natively no matter what the application asked for. Both of those are
whole classes of question that could not fail in that configuration --
not questions that happened to go unasked.

The glyph half is the measurable one. Two full builds of the same tree,
differing only in whether `main.cpp` calls
`QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering)`:

- through the suite's own `grabImage()` under `offscreen`, the two
  builds' page screenshots came out byte-identical, same md5;
- as real `seabass` binaries under `xvfb` with the GL backend forced,
  they differed by 0 pixels out of 1,600,000;
- and Sebastian, looking at the same two builds on a 2256x1504 panel at
  Plasma's 1.5 scaling, could tell them apart immediately: the letters
  that had looked shaved off along the baseline stopped looking that
  way.

A suite that cannot distinguish two binaries a person can distinguish at
a glance is not a strict suite. It is a blind one, and it reports green
either way.

### Two lanes, because one style cannot answer both questions

The first lane pins `QT_QUICK_CONTROLS_STYLE=Basic`, deliberately: on a
real display the KDE platform theme answers with Breeze, whose metrics
differ from Basic's, so an unpinned suite would measure Breeze on a
developer's machine and Basic in a container, and a green run on one
would say nothing about the other. That lane compares pixels like with
like.

It cannot tell you whether the program a Linux user runs behaves,
because `src/gui/main.cpp` deliberately does *not* set that variable and
the shipped app inherits the desktop's style. So there is a second lane
(`seabass_qml_desktop_style_tests`, 8d970086) running the same suite
under `org.kde.desktop`, with the same xvfb lock as the others so three
X servers cannot race. It registers only where `org/kde/desktop/qmldir`
is found, and says so rather than failing where it is not -- a container
without `kf6-qqc2-desktop-style` skips it.

On a Plasma desktop the app gets neither of the two but `org.kde.breeze`:
Plasma's platform theme gives `org.kde.desktop` to a `QApplication` only,
and Seabass is a `QGuiApplication`. So a third lane
(`seabass_qml_breeze_style_tests`, #303) runs the suite under that style,
with the platform theme on and a `kdeglobals` of its own that names Breeze.
It registers only where `org/kde/breeze/qmldir` is found, and
`tst_BreezeLane` fails if the lane gets another style than it asked for.

The two answers have already differed, which is the whole argument for
the second lane. Under `org.kde.desktop` the playlist picker's popup
rows came out **zero wide and unclickable**, and three pages failed to
instantiate on a TypeError thrown inside the style's own `ComboBox`.
None of it was visible from the pinned lane.

The find did not stop at the lane, and that is the part worth copying.
The same delegate binding -- `width: ListView.view ? ListView.view.width
: implicitWidth`, a row sized by its own content whenever it is not
inside a list view -- was also in `LibrarySourceToggle`, where no lane
could see it and three people had been looking straight at it all
afternoon. It was found on another platform by someone reading the fix
and going to look for the same shape, not by running anything: one row
painting nothing at all, another's name band five pixels tall beside a
twenty pixel glyph (9b55c8e8). A lane tells you a thing is broken. The
fix tells you what to search for.

There were three. `PlaylistRowDelegate` carried the same binding and is
used both in a plain list and in the Matching page's combo (f5515ac1).
And measuring the original on macOS found it *resolving* there, rows at
220 where `implicitWidth` is 160 -- which is the useful version of "it
does not fail on this platform": the control was never correct, it was
lucky, and which way the luck falls is decided by how a particular style
builds its popup.

This is what seabass#18 asked for, and it is worth knowing that the
issue's recorded diagnosis was wrong: it said the popup is a separate
native window under this style and that a click to the test's window
never reaches it. It is not a window. The rows were there and had no
width. A cause written down confidently is still a guess until a lane
exists to check it.

### Looking at the app under xvfb, and what that is worth

The app runs there, with the font size a scaled desktop would give it:

```
XDG_CONFIG_HOME=$(mktemp -d) \
QT_QPA_PLATFORM=xcb QSG_RHI_BACKEND=opengl LIBGL_ALWAYS_SOFTWARE=1 \
QT_FONT_DPI=144 \
    xvfb-run -a -s "-screen 0 1600x1000x24" build/src/gui/seabass
```

`QT_FONT_DPI=144` is Plasma's 1.5 scaling of a 96 dpi screen, and it is
what puts every other baseline on a half pixel: 11 pt measures 15 px of
ink at 96 and 21 px at 144. `QT_SCALE_FACTOR=1.5` gives you the
fractional device pixel ratio as well. The redirected `XDG_CONFIG_HOME`
keeps the run out of the real settings store on Linux; macOS and Windows
keep theirs where no environment variable reaches (CFPreferences, the
registry), so there set `SEABASS_HOME` to a scratch directory as well,
which carries the settings with everything else, as an INI file under it
(`gui/seabass_settings.hpp`). `ctest` sets both for every test.

Two things it will not give you, both found by trying:

- **The shipped style, reliably.** `QT_QUICK_CONTROLS_STYLE=org.kde.desktop`
  is the obvious way to ask for it, and the desktop-style lane above now
  runs the whole suite that way, 498 of 498. It hung once here, from a
  plain `qml6` process under xvfb: no window, no warning, no output,
  until it was killed. That was never reproduced afterwards and the lane
  runs reliably, so treat it as something that happened rather than as a
  property of the environment -- and if it happens to you, the lane is
  the thing that works.
- **The desktop's font rendering.** Xvfb starts with no Xft resources, so
  Plasma's hinting style and subpixel order never reach the app; what
  fontconfig supplies through `HOME` stands in for them, and it is not
  the same settings. Do not reach for `xrdb` to close that gap: here
  `xrdb -merge` exits 0 and leaves `RESOURCE_MANAGER` unset -- `xprop
  -root RESOURCE_MANAGER` says "not found" afterwards -- so a run that
  looks like it took the desktop's settings has taken none of them. That
  was believed and repeated in this project for two days before anyone
  checked the property.

So a hinting or baseline question ends on a real panel, with a person
looking at it. What is above gets you close enough to ask the question.
It does not answer it.

### And measure the ink, not a threshold

The same week produced the other half of this lesson. A QML test
measured a glyph's centre as the midpoint between the first and last
pixel row clearing a contrast threshold, and reported a catalog glyph
4.5 px out of line with its label. Most of that glyph's outline is
fainter than the threshold, so the band collapsed to a sliver and the
midpoint moved by pixels nothing on screen had moved by. Re-measured as
an ink centroid -- every pixel weighted by its distance from the
background, which is subpixel and sees faint ink -- the real offset was
0.36 px, and the two renderings are indistinguishable at 6x.

A metric that cannot see what it claims to measure does not fail safe.
That one invented work rather than hiding it, which is the rarer and more
expensive direction. `tests/qml/tst_LibrarySourceToggle.qml` carries the
centroid helper and the reasoning.

### A test count is not an invariant

"The suite is 181 tests" is a statement about one machine, one configure,
and one moment. It is not a fact about a commit, and it must never be
used as a tripwire for "did everything build".

Most `add_test` calls sit under `SEABASS_TESTS` and `TARGET
Qt6::Core`, which is not the interesting part. Eleven are gated on
something that varies by **machine or by configure**:

| Test | Gate |
|---|---|
| `seabass_qml_desktop_style_tests.<file>` | `SEABASS_KDE_STYLE_QMLDIR` (kf6-qqc2-desktop-style) |
| `seabass_qml_breeze_style_tests.<file>` | `SEABASS_BREEZE_STYLE_QMLDIR` (qqc2-breeze-style) |
| `seabass_qml_shader_tests.<file>` | `SEABASS_XVFB_RUN AND Qt6ShaderTools_FOUND` |
| `seabass_qml_tests.<file>` | `SEABASS_XVFB_RUN` (falls back to an offscreen registration) |
| `silence_probe_test` | `TARGET seabass_audio_qt` |
| `taglib_metadata_probe_test` | `TARGET seabass_taglib` |
| `taglib_duration_probe_test` | `TARGET seabass_taglib` |
| `stray_file_scan_test` | `TARGET seabass_taglib` |
| `stray_scan_live_test` | `TARGET seabass_taglib AND SEABASS_LIVE_STICK` |
| `change_summary_wording_test` | `TARGET seabass_edit` |
| `windows_removable_media_monitor_test` | `WIN32` |

On a macOS build directory, four of those ten do not register at all:
the two that need `xvfb-run` or the KDE style, the Windows one, and
`stray_scan_live_test`.

`stray_scan_live_test` settles it: it is gated on `SEABASS_LIVE_STICK`
**at configure time**, so two build directories on the same machine, at
the same commit, with the same compiler, legitimately register different
totals depending on whether a stick was plugged in when `cmake` last ran.

This was not theoretical. A count quoted from one machine as a property
of master was wrong by one on the platform it was measured on -- it had
been taken one commit earlier -- and wrong by two on the other platform,
for an entirely different reason. Both halves of the tripwire, green and
red, meant something narrower than they sounded.

The portable question is whether anything stopped being registered, and
the portable check is a name diff, not a number:

```sh
# on the base, then on the branch, in each build directory
ctest -N | sed -n 's/^ *Test *#[0-9]*: //p' | sort > /tmp/names.before
ctest -N | sed -n 's/^ *Test *#[0-9]*: //p' | sort > /tmp/names.after

comm -23 /tmp/names.before /tmp/names.after   # gone: the real alarm
comm -13 /tmp/names.before /tmp/names.after   # new: should be exactly yours
```

One thing that check does *not* answer, because it is easy to assume it
does: `ctest -N` lists what CMake registered, not what compiled. A test
that fails to build still appears.

Measured rather than reasoned about, since that is the point of this
section. A build directory configured from a clean worktree, with
nothing built in it at all -- zero test binaries on disk -- reports:

```
Total Tests: 181
```

So a name diff cannot tell "built and registered" from "registered and
failed to compile". **"Did everything build" is the build's own exit
status, and nothing else.** That check belongs beside the name diff, not
downstream of it.

### The move behind all of these

Every failure in this section and the ones around it is the same move,
and it is worth naming because it does not look like carelessness from
the inside: a measurement that was correct in a narrow frame, carried
into a wider one.

A mirror read as a silent no-op -- true of a mirror that no-ops, not of
this one, which throws. A sweep for swallowed failures matching
`ctx.log().record` -- true, and blind to the site that uses a local
`log.record`. A suite total -- true of one build directory at one
commit. A sampler preferring plans that exercise the OneLibrary mirror --
true of mirror coverage, and it silently dropped Engine coverage, because
every such plan targets rekordbox by definition.

None of those is a wrong measurement. Each is a right one asked to answer
a question it was never measuring. The habit that catches them is not
more care; it is stating the frame out loud -- *true of what, on which
machine, at which commit* -- because the frame is what goes missing, and
a number never carries its own.

**The sharper version, after it happened twice more.** Most of these are
one specific shape: **an aggregate standing in for its parts.** A suite
total was one build directory's count read as a fact about master. This
file's own spec-vs-parser check had a floor -- "fewer than this many
fields means the test read nothing and is not evidence" -- set on the
total across two spec/parser pairs, so when one pair fell out of the
extraction entirely the other pair's numbers covered for it and the run
reported agreement having compared half of what it claimed.

The fix, both times, was to stop comparing the number and start comparing
the things the number was summarising: per-name diffs instead of a count,
per-pair floors instead of a total.

And the trigger is narrower than "a total exists", which matters because
totals are usually fine -- that is exactly why this catches people who
are not being careless. Both floors were correct when they were written.
They went wrong when **the parts changed after the number was chosen**: a
second spec pair arrived, a second platform started running the suite, a
second build directory appeared with a different configure. So the
question to ask of any total a check rests on is not "is this right?" but
"what is it a total *of*, and has that set changed since?"

The production-code half of the same week -- how a write path should
behave when it meets input it was not built for -- is in
[`docs/write-path-rules.md`](write-path-rules.md). It is a separate rule
for a separate audience, but it comes out of the same three bugs.

## Check the artifact, not the reasoning

Four times in one day, across three machines, a measurement was correct
and its conclusion was wrong, because the thing measured was not the
thing under test. The reasoning was sound every time. That is what makes
this class expensive: there is nothing in the argument to find a hole in.

What actually happened, kept because the shapes differ and the lesson
does not:

- A QML suite was verified as passing "in every configuration". Every run
  had inherited a developer's saved settings. Against an empty profile it
  failed, and the failure was reported to a colleague as a defect in
  their fix.
- A before/after screenshot was rendered under a style neither platform
  ships -- Basic on Linux, the native style on macOS -- and shown around
  as a shipping bug. Under the style each app actually starts with, both
  pictures were fine. Two people did this independently on the same day.
- A round recorded three checks as "wrote no test results at all". The
  checks had passed; the rig binary was forty minutes older than the
  source that was supposed to be under test.
- A branch was declared not to work, with 1758 log lines as evidence,
  from a binary that did not contain the branch's new source file at all.
  Checking out a branch that ADDS a file needs a reconfigure; `cmake
  --build` relinks the old objects and says nothing.

The habit that caught every one of them is the same, and it is cheap:

- `nm <binary> | grep <the symbol you changed>` before believing a result
  about a branch. If the symbol is absent, the run proved nothing.
- Compare the built binary's mtime against the source you edited. The rig
  scripts do this for their own tools; do it by eye for anything else.
- Ask what the APPLICATION does at startup that the harness does not.
  `src/gui/controls_style.hpp` exists because the answer was "picks a
  different Qt Quick Controls style", and the suite had been testing a
  program nobody runs.
- Run against an empty `SEABASS_HOME` before calling anything verified.
  Inherited settings are invisible and they are what ctest and a new user
  will not have.
- For an archive, compare the manifest sha256, not the counts it reports.
  Two backups of the same library agree on every count and share no
  bytes.

None of this replaces the suite. It answers a narrower question that the
suite cannot: whether the run that just went green was a run of the code
in question.

## A test that asserts its own fixture

`MetadataRestorePage`'s screenshot case required the scan to have found
proposals -- which exist only when the metadata store holds something a
track on the stick is missing. It passed on any machine where somebody
had been working, and failed the first time it met an empty profile or a
stick freshly restored to its reference. The page was never wrong; the
case was asserting the DATA it was photographing.

A picture of a page should not require the page to have found something.
The case now waits for the scan, requires no error and a non-empty grab,
logs what it found and takes the picture either way -- and the harness
seeds the store with a cue the stick lacks, so the usual run photographs
a real proposal rather than an empty list. The seed makes the picture
worth having; removing the assertion is what stops it failing.

Worth recording how it was found, because neither route would have found
it alone and both were running the same evening: on macOS by making the
case RUN for the first time (it had been skipping on an unset variable
since it was written), and on Linux by running it in a sandbox profile
where its assumption could not hold. One found a test that never
executed, the other a test that only executed where it happened to be
true.

## A new guard has to be seen failing

A test written from a review finding encodes the pre-fix behaviour by
construction, which is exactly why it can be written wrong and never
noticed: a case that cannot fail passes for the same reason a correct one
does. So before a fix is called done, its test is run against the code it
was written to catch.

The mechanics, for a fix commit `F`:

```
git worktree add --detach ../worktrees/guard F^
cd ../worktrees/guard
git checkout F -- tests/the_test.cpp        # the new case, the old code
cmake -G Ninja -B ../../builds/guard -DSEABASS_EXPERIMENTAL=ON
cmake --build ../../builds/guard --target the_test && ../../builds/guard/the_test
```

These are `assert`-based programs, so the first failure aborts and hides
the cases after it. To check a second case in the same file, delete the
block that already went red and run again.

Two things the run can tell you, and both are answers:

- **It fails on its own assertion.** The guard is real. Note *which*
  assertion -- a case that fails on the setup one line earlier has been
  proved to abort, not to guard anything.
- **It does not compile**, because the case asserts on a member or a
  function the fix introduced. Add the member to the old code, defaulted
  to what the un-fixed code effectively did (`false`, usually), and run
  again. The point is to see the assertion fail, not the linker.

And if it passes, the case is wrong and gets rewritten until it fails --
the failure scenario it was written from is usually narrower than the bug.
`open_stick_backup_test` case 5b is the worked example: written as "the
archive is replaced by something unreadable", which the un-fixed code
already survived because it refused before touching the cache. The
scenario that actually destroyed the cache was an archive that *reads*
fine and only then turns out to hold no catalog -- past the point of no
return. Rewritten that way it fails against the pre-fix code and passes
against the fix.

## Plant your own precondition, never inherit one

A test that needs the world to be a certain way, and does not put it
that way itself, passes wherever somebody has already been working and
fails on a clean machine. Three of those turned up in one day, which is
what makes it a rule rather than an anecdote:

- a round started outside the sandbox profile, which S3 caught in ten
  seconds -- the check exists precisely because the rig cannot be
  trusted to have been launched correctly;
- an assertion that held only because the path it ran under happened to
  contain "Seabass";
- and a live screenshot case that asserted the data it was
  photographing.

The third is the instructive one (bff1919e). The rig points that case at
a stick to photograph whatever state the stick is in -- its own comment
says "fine for a screenshot and would not be for an assertion" -- and
the case then required the scan to produce proposals. It passed on a
developer machine, where the everyday profile holds a metadata store
somebody has been filling for weeks, and failed in the rig's sandbox
profile, where the store is empty at S1 time because the checks that
fill it run later.

Planting was tried first, from the second stick, the way
`test_12_metadataFromSecondStickSaveUndo` does, and rejected: storing a
hundred tracks' metadata reads a hundred tracks' artwork and costs ten
minutes a run, and it still yields nothing when both sticks were
restored from the same backup, because a proposal only exists where the
store holds metadata a stick track is missing. So the case now waits for
the scan to finish, requires no error and a non-empty grab, logs the
count and takes the picture either way.

Which is the other half of the rule: when a precondition cannot be
planted cheaply, the answer is to assert something the test can actually
own, not to keep asserting the thing it cannot.

## The anonymized fixture

`tests/fixtures/anonymized_library/` holds a real rekordbox export and a real Engine Library, both de-identified: every track's title/artist/comment/filename/playlist name is replaced with placeholder text, artwork and detailed waveform-display data are stripped, but everything else (BPM, key, cue positions and colors, ratings, play counts, playlist structure, beatgrid) is real. See `MANIFEST.txt` inside that directory for the exact counts and field-by-field policy from when it was last generated, and `src/infrastructure/rekordbox/rekordbox_library_anonymizer.hpp` / `src/infrastructure/engine/libdjinterop_engine_anonymizer.hpp` for exactly what each step does.

It's generated by `seabass-cli anonymize` -- the same command described below for user submissions -- run once against a real stick and committed directly, since the output is already de-identified. To regenerate it (e.g. against a different or updated real library):

```
seabass-cli anonymize --rekordbox /path/to/PIONEER --engine "/path/to/Engine Library" \
    --out tests/fixtures/anonymized_library \
    --hardware "..." --notes "..."
```

If the track/cue counts change, update the exact numbers `anonymized_fixture_integration_test.cpp` asserts against (its own comment says as much).

One design point worth knowing if you're touching the anonymizer: the same real track's obfuscated title/filename comes out **identical** whether it's read from the rekordbox output or the Engine output, even though the two catalogs are anonymized in completely independent runs. That's deliberate -- `domain::TrackMatcher`'s primary cross-catalog matching signal is exactly the (normalized) filename, so if the two anonymizers assigned placeholders independently (e.g. a per-run sequential counter), the *same* real track would get *unrelated* obfuscated filenames in each catalog, and sync-matching tests against the fixture would look broken even though nothing in the real app is. See `src/infrastructure/anonymization_placeholder.hpp`'s own comment for the mechanism (a deterministic hash of the real filename, not a counter).

## Test fixtures in three tiers

The analysis code (beat grids, waveforms, keys; see
`docs/track-analysis-plan.md`) is tested against three kinds of data:

| Tier | What | Where |
|---|---|---|
| 1 | Generated tracks with a known grid, made when a test runs; a few short encoded files where a codec is the point | in the repository |
| 2 | Real analysis data without audio: rekordbox grids and every waveform section, Engine grids and overviews, de-identified | a zip on the website, fetched on request |
| 3 | Real audio | private, on the developer's machines only; never on a server |

Tier 1 covers every code path, so a build that never fetches tier 2
(KDE's CI among them) loses accuracy evidence and no coverage. Tier 3
is for `tools/analysis_benchmark` only (`SEABASS_PRIVATE_AUDIO=<dir>`);
no test in ctest depends on it.

### Tier 2: fetching it, or pointing at it

```
cmake -DSEABASS_FETCH_FIXTURES=ON ...                  # download and unpack
cmake -DSEABASS_REAL_ANALYSIS_FIXTURE=<dir> ...        # use an unpacked copy (wins)
```

`cmake/SeabassFixtures.cmake` downloads
`real-analysis-2026-11-23.zip` from `SEABASS_FIXTURE_BASE_URL`
(`https://vizzzion.org/seabass/downloads/fixtures` by default) into
`<build>/fixtures/`, checks it against the SHA-256 pinned in that file,
and unpacks it there. A failed download or a wrong hash stops the
configure; it never quietly goes on without the data. A tree already
unpacked from the pinned zip is left alone. A published zip is never
replaced: a new fixture gets a new name and a new pin.

`real_analysis_fixture_test` is registered only when one of the two is
given (configure says "Real-analysis fixture: none" and names both
switches otherwise; the test is still built, wherever Qt is), and fails
when the directory's `MANIFEST.json` is missing or the tree does not
match it: every file's size and
SHA-256, and no file the manifest does not list. With a good tree it
reads every paired track through the app's own readers (rekordbox's
beat grid, PWAV, PWV4, PWV6, the scrolling and detail waveforms;
Engine's overview and grid) and compares the counts with the ones the
manifest took from the files' own headers.

`SEABASS_FIXTURE_BASE_URL` also takes a `file://` URL or a local server,
which is how the download path is tested before a zip is uploaded:

```
python3 -m http.server 8765 --bind 127.0.0.1 --directory <dir with the zip>
cmake -DSEABASS_FETCH_FIXTURES=ON -DSEABASS_FIXTURE_BASE_URL=http://127.0.0.1:8765 ...
```

### What is in `real-analysis-2026-11-23`

One real stick, cut down: the whole rekordbox export (1161 tracks), the
analysis files of the 59 tracks that are also in its Engine library,
and that Engine library (64 rows) with the player's own analysis and
`.rgb` overview files, laid out as a stick (`PIONEER/`,
`Engine Library/`). No audio, no artwork, no play history. Every name
and path is replaced by `seabass-cli anonymize --keep-waveforms`, which
keeps every waveform section and blob byte for byte and replaces
everything else the plain export replaces. `MANIFEST.json` in the zip
has the counts and the hashes; its `README.md` says the same as this.
The data arrangement is CC0-1.0.

### Regenerating it

From the private stick (`<private stick>`, holding `PIONEER/` and
`Engine Library/`), with a built `seabass-cli`:

```
python3 -I tools/make-real-analysis-fixture.py --seabass-cli <build>/seabass-cli \
    --stick <private stick> --work <work dir> --date <YYYY-MM-DD>
python3 -I tools/check-fixture-deidentified.py --source <private stick> \
    --candidate <work dir>/out/real-analysis-<YYYY-MM-DD>.zip --scratch <dir> \
    --extra <volume name> [--extra <other volume name>] \
    [--allow anonymize-MANIFEST.txt:<word>]
```

The first writes the zip and its `.sha256` to `<work dir>/out/`. Two
runs do not give the same bytes (Engine stamps the edit time, and
SQLCipher salts the OneLibrary mirror afresh), so the pin in
`cmake/SeabassFixtures.cmake` is the hash of the zip that is uploaded,
whichever run made it.

The second decides whether the zip may be published. It collects every
title, artist, album, genre, label, comment, cue comment, file name,
path component and playlist name from the source (export.pdb and
exportExt.pdb string by string, exportLibrary.db decrypted, every
Engine database, every ANLZ path, the stick's file names, the user
name) and looks for each in every file of the candidate, in UTF-8,
UTF-16LE and UTF-16BE, inside SQLite values and inflated Engine blobs
too. Any hit of four characters or more fails it. Shorter strings,
common words, format vocabulary (menu and colour names, schema words),
hits inside the numeric sections of an analysis file (waveform bytes
spell a four-letter name now and then) and hits in SQLite schema pages
are listed apart. `--allow FILE:TEXT` is for a word of the anonymizer's
own prose in `anonymize-MANIFEST.txt` that also happens to be a name
in the library: read each one before allowing it. Run it on the
un-anonymised source as the candidate once, to see it fail.

## Locks, sessions, and fake controllers

- `library_edit_lock_store_test` forks a child process (POSIX only) to
  hold a cookie, so the "owner is provably dead" staleness rule is
  tested against a real pid rather than a stub; the Windows build runs
  the remaining cases.
- `edit_session_save_loop_test` and `format_write_session_test` cover
  the save loop's cancel/failure points and the scratch-copy commit rule
  without Qt Quick (plain Qt Core).
- QML pages take their controllers and the edit registry as untyped
  properties (`property var controller`, `property var editRegistry`) so
  `tests/qml/tst_*.qml` pass plain JS objects with the properties and
  functions a test needs (see `fakeEditRegistry()` in
  `tst_StickListPage.qml`); the dialogs in `qml/common/` take a
  `session` the same way (`tst_EditModeDialogs.qml`,
  `tst_EditSessionHost.qml`). Pages guard their `Connections` with
  `ignoreUnknownSignals: true` for that reason.
- `SEABASS_SCREENSHOT_DIR=<dir> QT_QPA_PLATFORM=offscreen build/seabass_qml_tests -input tests/qml`
  saves a PNG per page the tests render; look at them for any visual claim.
- **Run the QML suite through `ctest`, not by starting the binary.** Two
  things go wrong otherwise, and both of them look like the code. Without
  `-input tests/qml` the runner takes whatever `tst_*.qml` it finds
  beside the binary, and a build directory can hold an old copy under
  `diag/` -- on 2026-09-21 that reported StickListPage at 6 passed and 22
  failed, with "Cannot create delegate" and uninitialised required
  properties, against a tree whose suite was green. And a direct run
  inherits the desktop's Quick Controls style, while `ctest` pins
  `QT_QUICK_CONTROLS_STYLE=Basic` along with a redirected
  `XDG_CONFIG_HOME` and a sandboxed `SEABASS_HOME`; under the desktop
  style a ComboBox popup is a separate window `grabImage()` cannot see,
  so the tests that measure painted ink fail for the environment rather
  than for the page. `ctest -R seabass_qml_tests` is the one that
  answers the question asked.

## The storm

`seabass_qml_storm_tests` (label `storm`, `tests/qml-storm/`) walks the
real `Main.qml`, with every real controller, through what a person and
the OS do to it, many times over, and checks after every step that
nothing has gone wrong in between. It exists for the one class of bug
the per-controller request tests (`docs/async-requests.md`) cannot
reach: two things happening at once that nobody thought to put side by
side.

```
cmake -DSEABASS_STORM_TESTS=ON <build>                 # register it; a default configure does not
ctest -R seabass_qml_storm_tests                       # 3 seeds of 150 steps and the page storm, six minutes
SEABASS_STORM_FIRST_SEED=17 SEABASS_STORM_SEEDS=1 SEABASS_STORM_VERBOSE=1 \
    ctest -R seabass_qml_storm_tests -V                # replay one seed, step by step
tools/storm-hunt.sh <build> <out> 1 200 4              # a hunt: 200 seeds in 4 processes
ctest -R seabass_qml_storm_desktop_style_tests         # the page storm again under org.kde.desktop, no seed walk
ctest -LE storm                                        # everything else
```

The page storm runs a second time under `org.kde.desktop` where that
style is installed (`seabass_qml_storm_desktop_style_tests`, no seed
walk). Under Basic a Menu's list never holds an entry it has scrolled
past; under the KDE styles it does, and the Add To submenu kept
destroyed entries for weeks while the Basic lane was green
(2026-11-05). Locally, the real thing is Breeze: run the lane's command
with `QT_QPA_PLATFORMTHEME=kde` and a copy of your `kdeglobals` in
`XDG_CONFIG_HOME`.

The lane is opt-in: `SEABASS_STORM_TESTS` is OFF by default, so a bare
`ctest` on a default configure runs everything but the storm, and on
Invent only the nightly and a release tag register it (`.gitlab-ci.yml`
sets the option from the pipeline's rules). Until 2026-10-29 every push
ran it too, and once the page storm joined the lane that cost each push
eight minutes on the shared runner and, one evening, the whole job to a
timeout. A hunt is minutes to hours of walks, so it is for a build on your
own machine with the option on. The default fits the twenty minutes it
is given, which is also why a hunt does not go through `ctest` (a
`TIMEOUT` property is not raised by `ctest --timeout`).
`tools/storm-hunt.sh` runs the same binary with the environment ctest
gives the test, read from `ctest -N -V`, and refuses to start if that
environment lets real sticks in. `SEABASS_STORM_STEPS` sets the walk's
length, `SEABASS_STORM_QUIT_STEPS` the quit leg's (0 leaves the leg
out), and `SEABASS_STORM_FAILURES=<file>` appends one line per failing
seed.

`tst_ScanPageStorm.qml` in the same lane is the other kind of storm: one
page, not the whole app. Browse's track list and the Matching panel's
This Playlist list are wheel-scrolled while their rows change under
them (staged edits, playlist switches, rescans, another track to match),
at every moment the wheel can land relative to the model's signals. The
check after each step is `ItemViewFixture` (`qml_test_main.cpp`), which
reads the ListView's own record of delegates it holds without having
asked for them and fails on one that has been destroyed, the read that
was the Browse crashes of 2026-10-17; it needs Qt's private headers
(`Qt6::QuickPrivate`), and without them the file only watches for the
crash itself. Four minutes by default and ten at a hunt's length
(`SEABASS_PAGE_STORM_SCALE=4`), which is why it is not in `tests/qml/`.

**The sticks** are copies of the anonymized fixture, three per seed. They
reach the app the way a real stick does, never by a side door: the media
factory's locator lists them and a hotplug is announced through its
monitor (`setStandInSticksForTesting()`, `announceMediaChangeForTesting()`
in `media_factory.hpp`), after which MediaController re-detects on its
own debounce and says `stickGone` through `StickEvents`. Both seams act
only while `SEABASS_IGNORE_REMOVABLE_MEDIA` is set, so they can put a
stand-in into an empty list and never let a real stick into it; the test
refuses to start without the variable. A pull renames the stick's
directory away, so its mount point is gone and every open by path fails;
a re-plug renames it back, sometimes with its catalogs rewritten in
between, as a player would. The directory the sticks sit in is
read-only, as `/media` and `/Volumes` are, so a write aimed at a pulled
stick fails instead of making its mount point again.

**On Windows** a stick is a drive letter, and a pull is the letter going
away. A rename cannot model it there: Windows refuses to rename a
directory while any file under it is open, and the app keeps its
catalogs open, so the storm would only ever have pulled a stick the app
was not reading -- the one pull that cannot race with anything. Retrying
the rename until nothing is open would have been the same thing, slower.
So each stick's copy stays where it is and a letter is mapped to it with
`DefineDosDevice` (what `subst` does, no elevation); a pull removes the
letter, a re-plug maps the same letter again. Every open by path then
fails, as it does when a real stick goes, while a handle the app already
holds stays open, exactly as a rename leaves one on Linux. (A real pull
fails those handles too, on their next I/O; neither platform's storm
models that.) The read-only mount directory has no counterpart and none
is needed: with the letter gone there is no path to write to. Letters
are taken from the free ones from Z down, given back when the seed ends
or the quit leg's process does -- a DOS device outlives its process --
and a letter a dead storm left behind (one pointing into a
`seabass-test-<pid>` storm tree whose process is gone) is taken back
before the next seed. The storm runs in a real window on the desktop;
Windows needs no xvfb for that. `tools/storm-hunt.sh` is Linux-only, so a
hunt there runs the binary itself with `SEABASS_STORM_SEEDS`, one
process at a time.

**The reads** are the real readers, through a catalog cache whose passes
the weather wraps (`LibraryCatalogCache::realStageForTesting()`): most
pass, some are slowed, some held until the stick "answers" (a later
step, or a rest), some of those cannot see their cancel token, and some
fail as an unreadable file. Every track read gets its stick's tag at the
end of its title (`[S1]`), which is how a page showing another stick's
tracks is caught.

**The walk** is picked by a seeded PRNG: insert, pull, quick re-plug;
open any page that reads a stick from the home page, and the pages those
open (two pages on one stick); Cancel, Back, Home, re-enter at once;
another playlist, format or stick; answer whatever dialog is up; stage
what a page offers and save it, with the stick pulled in the middle half
the time; wait. The weather changes now and then.

**What has to hold**, after every step: no QML warning or error (the
anonymized fixture's missing cover images excepted); the page in front
shows no track of a stick other than its own. Every 25 steps and at the
end the storm rests: calm weather, every held read answered, and then
within a bound nothing may say it is busy. Busy for three seconds with no
worker, read or write, running anywhere is a failure of its own: that is
the page stuck on "scanning" with nothing behind it. At rest no stick's
write lock is held unless its session still has staged work or is
writing, and a stick that carries a restorable record of a save it was pulled
out of has a session that can undo something. A save that finished with
its stick in leaves no lock and no note of a save in progress, and can be
undone if it wrote anything. The window is closed at the end within five
seconds.

**A frozen window** checks nothing, so a watchdog thread watches the
walk's clock: no tick for 30 s (`SEABASS_STORM_FREEZE_MS`) is a freeze.
It prints the last steps, writes every thread's stack beside the
failures file (through gdb, where ptrace allows it), and lets every held
read go, as a hung stick that finally answers would. A window that thaws
fails the seed; one still frozen 30 s later ends the process with the
seed on record.

**The quit leg**: the same binary is started again as the app
(`seabass_qml_tests --storm-quit`), walks the seed for a while, closes
the window the way a person does (a save running keeps it open; staged
changes are thrown away when asked) and then ends the way `main()` does,
through `endProcess()`. A save held up by a read that does not answer keeps the
window open by design; after 10 s the stick answers, after 20 s every
stick is pulled, as a person would do. The parent wants the process gone
within a minute of the walk's end with exit code 0, as
`async_request_exit_test` does for the helper alone. The minute starts
when the child says its walk is over, not when it starts: a Windows
Debug build takes about 75 s to walk the leg's 40 steps and then ends
2.5 s after it. The walk itself is bounded by
`SEABASS_STORM_QUIT_WALK_MS` (10 minutes).

**Memory.** Every seed builds and tears down the whole app, and a
process runs dozens of seeds. A hunt of four processes beside a build
once pushed this machine into the OOM killer; three processes of about
700 MB each are what `tools/storm-hunt.sh` is sized for.

**Replaying a seed.** The walk and the weather are decided by the seed
(the weather by each read's own key and count), so a seed walks the same
way again. What is not the seed's to decide is timing: which of two
threads gets somewhere first. A failure prints its seed and its steps; a
seed that fails once and passes on a replay is still a race, and the
steps say where to look. The minimised test goes into `tests/qml/` or a
C++ test, never into the storm.

**Running many at once** is what `tools/storm-hunt.sh` does: disjoint
seed ranges side by side, each with its own `SEABASS_HOME` and
`XDG_CONFIG_HOME` (the metadata store and the settings live there), under
its own `xvfb-run -a`, started a few seconds apart so two do not pick the
same display, from a frozen copy of the binary and of `tests/qml-storm`.

## Live tests against a real stick

`tests/qml-live/` drives the real pages with their real controllers
against a mounted stick: reads, staged edits, saves, cancels, undo,
the foreign lock, the process guard, the CLI probe, and
the stick being pulled. Nothing there runs under a default `ctest`; those
tests are registered only when the build was configured with
`-DSEABASS_LIVE_STICK` naming a mount point. Only ever
point it at a scratch copy of a library: it writes (through the normal
backup path, undoing where the flow has an undo).

```
tests/qml-live/run-live.sh /media/you/STICK /dev/sdX1 /tmp/shots
SKIP_PLAIN=1 tests/qml-live/run-live.sh ...   # only the orchestrated scenarios
```

The script runs one test function per process (a bare TestCase name
makes the QtQuickTest runner exit silently), plants a cookie owned by a
live `sleep` for the lock scenario, runs a copy of `sleep` named
`rekordbox` for the guard, calls `seabass-cli` while the test holds the
lock, and unmounts/remounts the device for the stick-pull scenario.
`LiveHelpers.js` has `findByType()` for reaching the controller a page
created for itself, `findByObjectName()`, and the stick list's row and
card finders (`stickRow()`, `cardInRow()`, `objectInRow()`), which
`tests/qml/tst_StickListPage.qml` imports across directories as well. Results and screenshots from the 2026-09-07 run on
the RV2 stick are noted in `docs/edit-mode-and-cancel.md`.

The QML test binary registers the same `SeabassGui` module as the app
(`SEABASS_GUI_*` lists in `src/gui/CMakeLists.txt`), so any page can be
instantiated in a test; `tst_PagesCompile.qml` checks that every page
at least compiles.

## Release rig: real sticks, end to end

Before a release, `tools/rig-shakedown.sh` runs every scripted check against
two TEST sticks and two reference full stick backups: restoring a reference
onto each stick, the read-only scans, edits saved and undone, full stick
backups (incremental, cancelled and kept or discarded, compacted, refused
while DJ software runs, restored onto the other stick), and Backup USB Stick
between the two. It ends by proving both sticks are exact copies of their
references again and the references were never written.

```
. ~/Seabass/e2e/env.sh        # a sandbox SEABASS_HOME and XDG_* profile
SEABASS_BUILD_DIR=~/builds/seabass RIG_STICK_A=/media/you/TEST1 RIG_STICK_B=/media/you/TEST2 \
    RIG_DEVICE_B=/dev/sdX1 RIG_REFERENCE_A=~/refs/A.zip RIG_REFERENCE_B=~/refs/B.zip \
    tools/rig-shakedown.sh ~/rig-out
```

When a gate has already run the whole suite green on the commit under
test, start a Linux round with `RIG_GATE_GREEN=<full commit id>`: S1-suite
then runs only the three tests that read a stick. It runs everything if
the id is not the one checked out, if tracked files have changed, or in a
release's round.

Build the rig's own tools before a round, and rebuild them after every
pull. A `rig_*` binary older than the archive format it reads does not say
it is stale: it says the data is wrong. A Windows round in September 2026
lost real time to `rig_restore` rejecting a valid, freshly written archive
with "manifest header is not a seabass stick manifest", and a standalone
zip probe was written to chase a reader bug that did not exist. The same
round then lost R1-R3 on both sticks to a `rig_read` of the same vintage,
which reported "the backup recorded no fingerprint" about a backup that
records one: two tools, two different misleading messages, one stale
build. Rebuild before you doubt the data. `rig_fake_dj` matters most, because it is the
one whose absence is silent: without it, FB7 and the guard scenario have
nothing to detect.

Only one rig may run at a time, and `rig-shakedown.sh` now holds an
`flock` to enforce it (d9137a14): a second round is refused with the
holder's pid, output directory, start time and sticks, and the lock is
released however the first one dies, `kill -9` included. `RIG_NO_LOCK=1`
is the deliberate way past it, for a second rig against different
sticks.

The lock's first version could refuse a round and then not say who held
it: `exec 9>"$file"` opens for write, which truncates, and the process
being refused opens the file before it finds out it cannot lock it. It
erased the pid, directory, start time and sticks, and then printed the
empty file it had just made. `<>` instead, and the truncation moved to
after the lock is held (c0f28751). Worth knowing as a shape rather than
as a bash detail: the diagnostic was destroyed by the thing that was
about to print it, and only running two real rigs against a scratch lock
showed it.

It then happened for real, within the hour, to the round that was
running: a test invocation of a second rig -- made before the fix -- had
erased the live lock file, so when that round needed killing, the pid to
kill it by was gone and it had to be found with `ps`. The shape was
written down from reading the diff before it had cost anybody anything,
and then it cost somebody something.

It exists because on 2026-09-21 two rounds ran against the same two
sticks for about ten minutes, each restoring and writing under the
other, and both had to be thrown away. What makes it worth a lock rather
than a convention: neither round reported anything unusual while it
happened. The damage surfaced as ordinary check failures several steps
downstream, on a stick that had been changed by somebody else.

Both sticks are overwritten, several times. The references are only read;
their size, modification time and manifest checksum are recorded before the
run (`RIG_REFERENCE_PRINTS`) and compared after it. Each check writes
`<out>/<check>.log` and a `PASS`/`FAIL` line to `<out>/summary.tsv`; a run of
several hours that reports PASS in minutes is suspect, so read the logs.

The board keeps two tabs, each of which can reach 100%: the checks a round
runs on its own, and those that need a person on that platform. A summary
line for a manual check carries a third column, `manual`
(`<check>\t<verdict>\tmanual`); a line without one is automatic. Which checks
are manual is `rig_manual_ids()` in `tools/rig-platform.sh`: the by-hand checks
of docs/manual-testing.md (`P1-player-hardware`, `P3-pull-mid-save`,
`P4-player-first-load`)
everywhere, and on Windows also D2's format (a UAC prompt), the stick pull and
H1. A manual check nobody has done in this round is `PENDING` -- still to do,
not failed -- and a person who does it reports its `PASS` or `FAIL` for the
board. That is for the manual set only: an automatic check that skipped or
did not run is a `FAIL`, as it always was.

A round asks for a manual check only when it is due (`tools/rig-human-gated.sh`):

- the code it tests changed since the commit it last passed at on that
  machine (the script lists the paths per check), or
- the round is a release's, run with `RIG_HUMAN_CHECKS=all`, or
- `RIG_ONLY` names it (for the stick pull, the live bundle it runs in), or
- the rig cannot tell: no recorded pass, uncommitted changes, a recorded
  commit this history does not hold. A release tag is no pass.

One that is not due is written `NOTDUE` (`<check>\tNOTDUE\tmanual`), and the
board shows it as not due: neither done nor to do. The rig records the pass
of a manual check it runs itself (D2 on Windows). A person who has done one
by hand records it, so that later rounds stand on it:

    tools/rig-human-gated.sh passed P3-pull-mid-save

W8, X3 and X5 (`W8-delete-orphans` with the restore before it,
`X3-file-failures-as-issues`, `X5-moved-file-found`) are left out of a round
that is not a release's, and written `NOTDUE`: ctest runs the same on virtual
sticks (`clean_up_then_delete_test`, `track_file_presence_test` and the
`rig_*_on_folder_test`s). `RIG_HUMAN_CHECKS=all` runs them on stick B, and so
does `RIG_ONLY` naming one.

`tools/rig-human-gated.sh due <check>` says whether a check is due and why.
The passes are kept in `~/Seabass/e2e/human-gated/` (`RIG_HUMAN_STATE`), one
file per check, per machine.

Some checks run several tests. Those write one `PASS`/`FAIL` line per test
into `$RIG_PARTS` (`tools/rig-parts.sh` for shell, `tools/rig_parts.hpp` for
the rig's C++ programs, `RIG_PART_SUFFIX` to tell two runs of one program
apart) and `check()` puts those lines in the summary instead of its own
single verdict. `RIG_BUNDLES` at the top of `rig-shakedown.sh` lists them.
A test's name is its row on the shakedown board, so the board can say which
of the ten live edit-mode tests failed rather than reddening all ten -- and
every id those scripts write has to exist on the board, or the recorder
refuses it. Declare the ids up front with `rig_parts_declare`: a bundle
that dies halfway then still accounts for the tests below the fault, as
failures, instead of leaving the board to keep last round's green for them.

The sandbox profile (`SEABASS_HOME`, `XDG_*`) covers every platform,
the app's settings included: under `SEABASS_HOME` they are
`config/seabass.ini` there (`gui/seabass_settings.hpp`), which is the
file S3 asserts the round wrote. `XDG_CONFIG_HOME` reaches the settings on
Linux only; Qt ignores it on macOS, which writes a property list, and on
Windows, which writes the registry key `HKCU\Software\seabass\seabass`
(measured; see the same header). So S3 and X4 also read the everyday
settings before and after the round and fail if anything moved. On
Windows that reading needs `reg` on PATH, and both checks fail saying so
if it is missing, rather than comparing two placeholders and passing.
Both, not just S3: `RIG_ONLY` runs a check by name, and X4 on its own is
then the only guard there is.

The pieces run on their own too, each ending in `RIG RESULT: PASS` or
`FAIL` with a matching exit code:

- `rig_restore <archive> <stick> [--execute]`: exact restore, then zero
  changes left and every catalog file equal to the manifest's checksum.
  Without `--execute` it only checks.
- `rig_read <stick> [<archive>]`: catalog counts and the read-only scans,
  timed, without writing to the stick.
- `rig_moved_file <stick>`: check X5, issue #103. Moves one track's audio
  file into another folder under Contents and runs Library Health's
  moved-file check the way the app runs it (the missing split, the files
  no catalog names, `domain::findMovedFiles`): exactly one finding, for
  that track, with exactly one candidate at high confidence (the same
  name and size), and nothing found once the file is back. The file is
  put back whatever happens, as `rig_file_failure` (X3) puts its plant
  back; a stick that already has a track pointing at a missing file is
  refused, since the check could not tell its own finding from that one.
- `rig_fs_repair [--keep]`: Library Health's filesystem repair end to end,
  on a FAT32 loopback image the tool damages itself -- no stick and no
  root. It clears FAT32's clean-shutdown bit and wrongs the free-cluster
  summary (what an unclean unplug leaves), mounts the volume read-only,
  and then checks the whole path: Seabass sees it as read-only, the
  platform's repair reports it consistent again, the volume takes writes,
  and every file written before the damage is still whole. Linux attaches
  the image through udisks2, macOS through `hdiutil`; Windows has no
  unprivileged way to attach one, so there the repair stays manual.
- `rig_backup <stick> <archive> [--expect ... | --expect-refused | --cancel-at P keep|discard]`
  and `rig_compact <archive>`: a full stick backup verified, not hollow, and
  compaction freeing exactly what it promised.
- `rig_clone` and `rig_advise`: Create/Update Backup USB Stick between two
  sticks, and what the stick list advises for each.
  `rig_clone --expect-too-small` checks only the preview: the target has no
  room, which is what disables the card on the page, and nothing is written.
- `rig_delete_backup <backup dir> <archive>`: Manage Backups deleting one
  archive -- refused while a helper process holds the archive's write lock,
  archive and journal gone afterwards, every other backup still there with
  the same size and modification time. It deletes for real, so it refuses
  an archive outside the folder it was given, one that is or sits beside a
  reference named in `RIG_REFERENCE_A`/`RIG_REFERENCE_B`, one it cannot
  write, and one Manage Backups cannot read as a backup. Both
  `RIG_REFERENCE_A` and `RIG_REFERENCE_B` must be given (a full run exports
  them), or it refuses to delete anything at all unless
  `--no-reference-guard` says otherwise. It needs `fork()` to hold the lock
  for the refusal, so it refuses on platforms without one rather than
  deleting with that half of the check unproven.
- `tools/rig-edits.sh <stick> [baseline]`: add a cue, Clean Up one group and
  a Library Health repair, each saved and undone (`rig_plant_repairable`
  plants the repairable issue and puts the file back), and W10, Sync after
  Rekordbox Export: `rig_engine_update` plants a baseline lacking one
  track and removes that track's Engine row, syncs through the page's
  controller, asserts the proposal is empty and the row is back in its
  playlists, undoes, compares the catalogs byte for byte and puts the
  plant back. W11, the OneLibrary cue-table repair (#57) on Library
  Health's page: `rig_plant_cue_drift` writes cues into three rows' cue
  tables that their analysis files do not hold (the references have no
  such row of their own), Repair All is saved and undone through the
  page, and the library is put back byte for byte. `RIG_EDITS_PARTS`
  picks the checks (the round runs W10 as a check of its own);
  `RIG_SCRATCH_STICK=1` with `RIG_EDITS_PARTS` naming W10, W11 or both
  runs them against a folder laid out as a stick, with no hardware.
- `tools/rig-analysis.sh`: checks A1 to A10 and FB10 to FB12, issue #245, on a virtual stick
  that `rig_analysis` lays out in a scratch folder from
  `tests/fixtures/testshark_t73`: no hardware and nobody needed. The cues
  (names, non-ASCII ones too, colours, loops, memory cues) are written into
  the files by `tools/rig_virtual_stick.*`, not by Seabass's own cue
  writers, and what they are compared with is read before the operation.
  A1 runs Analyse again and then Restore original analysis, and compares
  the analysis files, `export.pdb`, `exportLibrary.db` and `m.db` after
  each. A2 SIGKILLs Analyse again at four moments of its save: every cue
  that has moved must be in the cue-origins record, and a fresh process
  must read all three libraries and undo the save. A3 settles one Sync
  conflict for Engine: that pad moves and every other cue stays as it was.
  A4 aligns cues that are 6 to 15 ms off their beat, then puts them back
  with "Cue points Seabass moved", and compares after each.
  A5 backs up the metadata of two sticks with the same tracks and other
  beat grids, takes analysis files and an Engine analysis away from one,
  and wants that stick's own back (not on Windows, where two folders are
  one stick). A6 reads the grids Analyse again wrote as the players do: no
  tempo jumps from beat to beat, and a real change of tempo followed.
  A7 damages one entry of a cue list (or Engine's quickCues, or removes the
  `.EXT`): both Syncs, Cues on Duplicate Copies, Clean Up and Metadata
  Backup may lose no other cue, the other tracks are saved, and Restore
  Metadata brings the damaged list's cues back and leaves Engine's alone.
  A8 syncs tracks with a hot cue in their first second: it stays as it was.
  A9 runs Analyse again where Engine lacks a cue of rekordbox's or has ones
  of its own: every cue on a beat follows in the library that has it, and
  Restore brings them back. A cue moved, deleted or added in Engine after
  the review leaves that track's cues where they are, and so do Engine's
  cues that cannot be read: the save ends, and nothing is written over them.
  A10 backs the metadata up after a Sync, empties rekordbox's cue lists and
  restores: the cues come back with their names and colours, and one that
  got another name since keeps it.
  `rig_backups` has the full stick backups, judged by restoring them: FB10,
  two other sticks' backups under this stick's name, and a write-protected
  and a linked backup; FB11, the stick pulled or exchanged during an
  update (not on Windows, which will not rename a folder with files open in
  it); FB12, an update that was killed. There a file on the virtual
  stick stands in for its UUID, and a pull is its folder renamed away.
  `RIG_ANALYSIS_PARTS` picks the checks. The same ones are the ctest cases
  `rig_analysis_A1` to `_A10` and `rig_backups_FB10` to `_FB12`, labelled
  `integration`.
- `tools/rig-clones.sh`: the two-stick Backup USB Stick checks.
- `tools/rig-interrupted-save.sh <stick> <device or ""> [shots] [baseline] [digests]`:
  check F6, issue #48. `tst_LiveInterruptedSave` starts a Sync save and
  the script SIGKILLs it once the first track is written (`taskkill /F` on
  Windows), then unmounts and mounts the stick where the platform can:
  the files a pull leaves are the files a crashed writer leaves, and an
  unmount cannot stand in for a pull, since a lazy unmount lets the
  writer finish. `rig_journal_state` lists what the save left (journals
  and whether their header is live, logs, the save's note), a fresh
  process must read every catalog, offer Undo Last Save and take it, and
  the catalogs must be the baseline again. The stick is restored from
  `RIG_REFERENCE_B` before and after. The manual P3 (a real pull) stays.

The live QML tests carry the checks that need real pages rather than a
tool, one test function per process (a bare `TestCase` name makes the
runner exit 0 without running anything):

- `tst_LivePages.qml`: Statistics and Stick Performance load with figures
  that fit the library, and Manage Backups lists both reference backups
  with their stick, size and counts and browses one read-only. The
  performance page is only ever measured here -- its write test, its
  scratch-file variant and the wear check all write to the stick.
- `tst_LiveQuit.qml`: leaving with unsaved changes, both ways out. Discard
  must leave the catalogs alone; Save must write everything staged and
  only then leave. The saved change is undone again.
- `tst_LiveFullStick.qml`, with `SEABASS_RIG_FULL_STICK`: a save on a
  stick with a few MB left, and an undo on a nearly full one.
  `rig-shakedown.sh` runs these (and C6's too-small target) on a 400 MB
  exFAT disk image holding the anonymized fixture
  (`tools/rig-small-stick.sh`). A release's round
  (`RIG_HUMAN_CHECKS=all`) runs them on stick A, as does Windows, or a
  machine without the tools to make the image, which the round says at its
  start. Either way it fills the stick with a filler file first and deletes
  it afterwards. An undo refused for space is judged by the test itself:
  the catalogs and analysis files are as the save left them.
- `tst_LiveEditMode.qml`'s `test_13`, with `SEABASS_RIG_DELETE_ORPHANS`:
  Free Up Space, cancelled part-way and then finished. It plants
  its own list by saving a Clean Up and not undoing it, and deletes audio
  for good, so the runner restores the stick right afterwards.

`tools/rig_save_backups <stick>` lists the automatic backups a round's
saves left on the stick and asks the store whether each is restorable.

### On macOS, with disk images for sticks

The same scripts run on a Mac: `tools/rig-platform.sh` puts Homebrew's GNU
coreutils and findutils first on `PATH` (`brew install coreutils
findutils`) and swaps `udisksctl`/`lsblk`/`/proc` for `diskutil`/`ps`. With
one free USB port the sticks can be mounted disk images, which the app
lists only when `SEABASS_ACCEPT_DISK_IMAGES=1` (the rig sets it):

```
hdiutil create -size 32g -type SPARSE -fs "MS-DOS FAT32" -volname VSTICKA -layout MBRSPUD vsticka.sparseimage
hdiutil create -size 64g -type SPARSE -fs ExFAT -volname VSTICKB -layout MBRSPUD vstickb.sparseimage
hdiutil attach -nobrowse vsticka.sparseimage; hdiutil attach -nobrowse vstickb.sparseimage
SEABASS_BUILD_DIR=~/Seabass/builds/<name> RIG_REFERENCE_A=... RIG_REFERENCE_B=... tools/rig-shakedown.sh ~/rig-out
```

`RIG_STICK_A`/`RIG_STICK_B` default to `/Volumes/VSTICKA`/`VSTICKB` there,
and `RIG_DEVICE_B` to B's device node. A disk image is not a USB stick: it
proves the app's logic end to end, not how a real stick or its bus behaves,
so a release round still wants real sticks. Quit rekordbox and Engine DJ
first -- every write is refused while either runs.

A stick pull is simulated by unmounting and remounting the device
(`run-live.sh`); a pull in the middle of a save still needs someone at the
machine. What is left for a person: playing a restored stick on Pioneer
or Denon hardware, the Windows run with a physical replug, and filing an
issue for whatever failed.

## Testing against real libraries

The donated-library corpus, what anonymizing keeps and what that costs a
test, and how the three purposes (integrity, stability, speed) map onto
every cleaning and sync function:
[`docs/real-data-testing.md`](real-data-testing.md). Short version: assert
work counts, not wall-clock seconds, because timing is a property of the
medium and not of the data.

## Track analysis: synthetic tracks and the grid benchmark

Beat grid analysis is measured against grids whose truth is known
(`docs/track-analysis-plan.md`). Two tools, both built with the tests:

    synth_track --list
    synth_track --preset ramp-100-125 --out ramp.wav --grid ramp.tsv

renders one of the synthetic tracks (`tools/synth_track/`: a simple dance
track with kick, snare or clap, hats, bass and pads, whose tempo may stay
put, drift, ramp, step or alternate, whose drummer may scatter around
the beat) as a 16-bit mono WAV, and writes its true grid one beat a line.
`synth_track_test` checks that the kicks in the audio sit within 1 ms of
that grid. Tests render what they need when they run; nothing is
committed.

    analysis_benchmark synth --preset all --shift-ms 7.25 --check
    analysis_benchmark libraries <stick root> --tsv out.tsv [--audio-root DIR]

The first runs every registered analyser over the synthetic tracks and
scores it against the truth (`domain/beat_grid_comparison.hpp`); with
only the oracle registered, `--check` proves the arithmetic (ctest runs
it). The second compares the Engine grid with rekordbox's on every track
a stick holds in both, rekordbox's put on Engine's timeline with the
player's lead-in code, Engine minus rekordbox. It reads only: the
catalog files are copied to a scratch folder and opened there. An MP3's
lead-in is read from its audio under `--audio-root` (the stick root by
default); a stick copy without audio shows MP3 rows uncorrected and says
so in the `timeline` column.

### The baseline: Mixxx's method

Phase 2 measures the method Mixxx uses, unchanged, inside the benchmark
only. Configure with

    cmake -DSEABASS_ANALYSIS_BASELINE=ON <build dir>

and CMake fetches Mixxx's tree at the 2.5.3 release (pinned by commit
and SHA-256, `cmake/SeabassAnalysisBaseline.cmake`) and builds its copy
of qm-dsp (GPL-2.0 or later) into a library only `analysis_benchmark`
and `analysis_baseline_test` link. Mixxx's own plugin code and its
ironing are ported in `tools/analysis_baseline/` with Mixxx's notice. With
the option off, the default, nothing is fetched and the build and the
test list are as before.

It registers four analysers: `qm-raw` (the tracker's beats as they
come), `mixxx-constant` (Mixxx's default: one constant grid with its BPM
rounding), `mixxx-constant-unrounded` (the same without the rounding),
and the key detector `qm-key`. `analysis_benchmark synth` runs them over
the generated tracks (`--analyser` picks some), and a new mode runs them
over real audio:

    analysis_benchmark audio <stick root> --analyser all --jobs 3 \
        --scratch ~/scratch --tsv ~/scratch/baseline.tsv \
        [--half tuning|heldback|all] [--limit N] [--audio-root DIR] \
        [--decoder analysis|qt]

Every rekordbox track with a grid and its audio file is decoded as an
import decodes it (`openAnalysisPcmSource()`: FFmpeg's libraries where
the build has them, Qt Multimedia otherwise; `--decoder qt` asks for Qt
Multimedia in any build, and each TSV row names the decoder it was read
through) and analysed; rekordbox's grid is put on
Engine's timeline as the `libraries` mode puts it, and the summary is
per analyser, for all tracks and for the "agreed subset" (Engine and
rekordbox agree by the `libraries` rule), by format and by tempo band,
with the 30 worst tracks by row id. Keys are classed against rekordbox's
and Engine's (same, relative, fifth up or down, parallel, other). The
library is split once by a hash of each track's rekordbox path into a
tuning half and a held-back half; `--half` defaults to `tuning`, and the
held-back half stays unread until an analyser has been tuned. The stick
is only read: the catalogs are copied to the scratch folder first. The
TSV names files, so it belongs in a scratch folder, never in the
repository. `--jobs` goes up to 16; more than 3 only where the memory is
there, since a decoded track is held whole and more decoders at once
have run a laptop with 32 GB out of memory. In place of a stick the
first argument may be a track list, one track a line: row id, audio
file, rekordbox analysis file, key, tempo.

`--tempo-range LOW-HIGH` (BPM), in the `synth` and the `audio` mode, is
the range Seabass's own analyser gives its tempos in; the default is
70-180, which is rekordbox's default and the range the reference grids
were analysed with. Run a collection with another range only to see what
the range does: its rekordbox grids were not made with it.

`--grid-choice whole-bpm|static|both`, in the same modes, turns on the
choices Preferences has about the grid, off by default: prefer a whole
BPM, only static grids.

`--beats DIR`, in the `synth` and the `audio` mode, writes every grid
that was compared as `<track>.<analyser>.tsv` and the grid it was
compared against as `<track>.reference.tsv`, one beat a line (ms and the
place in the bar), for looking at two grids side by side. A real track
has its grid there: `DIR` is a scratch folder too.

`analysis_benchmark grids <dir> <name> <reference dir> --tsv out.tsv
[--reference NAME]` compares beat lists with beat lists, with no audio:
every `<track>.<name>.tsv` in `<dir>` against `<track>.reference.tsv`
(or `.NAME.tsv`) in `<reference dir>`, by the same measure and into the
same TSV as the `audio` mode. It is how a grid that was not made here is
scored (Engine DJ's own, read out of a copy of its database into such
lists; another tracker's) and how one reference is held against another.
Run on the lists an `audio` run wrote, it gives that run's numbers
again, which is its check.

The drift (`drift` in the `synth` table, `drift_ms` in the TSV) is how
far a grid runs away from the reference over the track, which is what a
tempo that is a little off adds up to; `domain/beat_grid_comparison.hpp`
says how it is followed across holes, stray beats and jumps.

`analysis_baseline_test` (registered only with the option on) checks the
ported ironing against beat lists made by hand, the three beat analysers
on generated tracks within the tracker's own 11.6 ms step, and the key
detector on the generated tracks whose key it names correctly.

## Measuring write performance

Benchmarking a save against real removable media has its own traps (a USB
stick's controller schedules its own garbage collection, so whichever thing
you measure first can look thirty times slower than the same thing measured
later). The method, the tools in `tools/`, and the running log of results are
in [`docs/write-path-performance.md`](write-path-performance.md).

## Submitting your own library for testing

If you'd like to help test Seabass against hardware or a library shape Sebas doesn't personally have, you can generate the same kind of anonymized export from your own stick and send it in:

```
seabass-cli anonymize --rekordbox [PATH] --engine [PATH] --out DIR \
    --hardware "what you use" --notes "what you'd like tested"
```

- **Nothing is sent anywhere automatically.** This command only ever writes files to `DIR`. There is no networking code in this project at all; review what's in `DIR` yourself, then attach it (zipped) to an email to **sebas@kde.org** if you're happy with it.
- Every real track is included. The command prints the size of the zip it wrote, so you can see what you would be attaching.
- `MANIFEST.txt` in the output tells you exactly what's included and excluded; read it before sending.
- This data may be published as part of the project's test suite (the same way `tests/fixtures/anonymized_library/` is). If there's anything in your `--hardware`/`--notes` text you wouldn't want published, leave it out of those fields and mention it directly in your email instead.
