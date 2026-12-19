<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Changes

One section per version: what changed in the interface, and which
revisions went up. The headers say how things are now; this file says how
they came to be.

## 0.13.0

No change of the interface. GridRevision went up to 8: a track that
steps to another tempo in its first or last quarter, and holds it for a
tenth of the track or more, is followed. It had the straight grid of the
longer part before, off the beat in the rest.

## 0.12.0

Binary compatibility, after KDE's policy (`docs/binary-compatibility.md`,
new). No revision went up: every result is the same as under 0.11.0, to
the last bit, and so is everything Seabass stores.

### Policy

- Before 1.0 the SOVERSION follows the minor version: the target's
  `SOVERSION` is `0.12`, and from 1.0 on it is the major version alone
  (the shared build came with it, see Packaging). The result structs stay plain value structs:
  adding, removing or reordering a member, or changing its type, breaks
  the binary interface and raises SOVERSION. README, `version.hpp`,
  the main page and the new page say so.
- Enums may grow at the end and flag enums by the next bit, neither a
  break; a caller handles a value or a bit it does not know.

### Export

- `export.hpp`: `MUSICANALYZE_EXPORT` on every public class, struct and
  function. The library is compiled with hidden visibility and hidden
  inline functions, so only what the headers mark is exported. Static
  needs no definition; a shared build defines `MUSICANALYZE_SHARED`
  (and `MUSICANALYZE_BUILDING` for its own sources), which gives
  `__declspec(dllexport)`/`(dllimport)` on Windows.

### Classes

- `Analyzer` has a d-pointer: its private part holds the grid analyzer,
  the key analyzer and the waveform meter, which it held by value before.
  Its destructor and move operations are declared in the header and
  defined in the library, as they are for the other classes.
  `sizeof(Analyzer)` is one pointer.
- `BeatGridAnalyzer`, `KeyAnalyzer`, `WaveformMeter` and
  `experimental::MixMeter` keep their layout: a pointer to their state
  and their cancel flag (and `BeatGridAnalyzer` its `CachePolicy`).
  Neither changes size when the work inside does.
- A moved-from `Analyzer` is spent: `feed()` and `cancel()` do nothing
  and `finish()` gives `AnalysisError::AlreadyFinished`.
- `isValid()` on `BeatGridAnalysis`, `KeyAnalysis`, `Waveform` and
  `experimental::MixMeasures`, and `operator==` of `TempoRange`,
  `MusicalKey` and `Revisions`, are compiled in the library now, not
  inline in the header: no inline function reads a member.

### Enums

- `AnalysisError`, `CachePolicy`, `GridShape`, `PitchClass` and `Mode`
  say their underlying type, `int`, which they had implicitly: their size
  is unchanged. There is no `Count` or `Last` value, and none will come.
- They stay plain enums, as each is a choice of one: `GridShape`
  (`StraightWholeBpm` is named for what it does, not a combination one
  could take apart), `Mode`, `PitchClass` (the twelve, never more),
  `AnalysisError` (one reason a result has none) and `CachePolicy` (keep
  or release: the two cannot be combined).

### Flags

- `flags.hpp`: `Flags<Enum>`, a set of an enum's flags in the manner of
  QFlags, with the standard library only and everything constexpr: `|`,
  `&`, `^`, `~`, `|=`, `&=`, `^=`, `==`, `testFlag()`, `testFlags()`,
  `testAnyFlag()`, `testAnyFlags()`, `setFlag()`, `fromInt()`,
  `toInt()`, an explicit `operator bool` and `!`. The enum needs an
  unsigned underlying type and a power of two a flag;
  `MUSICANALYZE_DECLARE_FLAG_OPERATORS(Enum)` beside it lets two values
  combine with `|`, `&`, `^` and `~`.
- `experimental::GridRefusal` is the one flag enum: several rules may
  refuse one grid, so a result holds a set of them. It moves onto
  `Flags`: `MixGridFit::refusals` is a `GridRefusals`
  (`Flags<GridRefusal>`, the same size), and its hand-written operators,
  `hasRefusal()` and `hasAnyRefusal()` are gone: `refusals.testFlag(r)`,
  and `refusals` (or `!refusals`) for whether there is any. Unlike
  `hasRefusal()`, `testFlag(GridRefusal::None)` is true for the empty set,
  as QFlags has it.
- Nothing else in the interface is a set: there is no option of what to
  analyze or which parts to measure (an `Analyzer` always gives the grid,
  the key and the waveform), and the bools left in results
  (`MixMeasures::isKickSteady`, `hasDownbeat`, `GrooveFit`'s three
  `is...Compared`) are separate facts of a value struct. A flag enum for
  any of those that comes later uses `Flags`.

### API documentation

- `-DMUSICANALYZE_DOCS=ON` (off by default) adds the target
  `musicanalyze_docs`: Doxygen over the public headers and the binary
  compatibility page, HTML in `docs/api/` of the build directory. It
  warns on every undocumented public item, parameter and return value
  (`WARN_IF_UNDOCUMENTED`, `WARN_NO_PARAMDOC`, `WARN_IF_INCOMPLETE_DOC`)
  and fails on any warning; `musicanalyze_api_docs_test` runs it where
  the tests are on. The move assignments now say what they return, so
  the headers give no warning.

### Tests

- `musicanalyze_export_lint`: every class, struct and function in the
  headers carries `MUSICANALYZE_EXPORT`; no member function body or
  `= default` in a class; no public data in a class; every enum has an
  explicit underlying type.
- `musicanalyze_abi_test`: `Analyzer` is the size of one pointer, the
  five classes are move-only, the plain enums are `int`, and a moved-from
  `Analyzer` is spent.
- `musicanalyze_flags_test`: `Flags` by static_assert and at run time.
- `musicanalyze_docs_test` checks the policy is written down.
- `musicanalyze_package_test` (standalone builds): installs the build,
  checks what it installed, and builds and runs `tests/consumer` against
  it with `find_package` and with pkg-config.
- The four tests that take minutes carry the label `slow`.

### Packaging

No change to the interface.

- A shared build: `-DBUILD_SHARED_LIBS=ON` standalone, or
  `MUSICANALYZE_SHARED` for this library alone. Static stays the default,
  and a project that carries the directory gets it static unless it sets
  `MUSICANALYZE_SHARED`.
- Install rules for a shared library too (`LIBRARY` and `RUNTIME`), the
  headers only (not `mainpage.dox`), and `MUSICANALYZE_INSTALL` to turn
  them on or off (on standalone, off carried).
- The CMake package is made by `configure_package_config_file()` from
  `cmake/musicanalyzeConfig.cmake.in`; its version file asks for the same
  minor version before 1.0 and the same major version from 1.0 on.
- `musicanalyze.pc` for pkg-config.
- The licence texts in `LICENSES/` in the directory, so a copy of it
  alone is REUSE compliant; installed under `share/licenses/musicanalyze/`
  beside the README and this file under `share/doc/musicanalyze/`.
- The README stands on its own: a link where it pointed into the
  Seabass repository, the build options, what is installed.

## 0.11.0

No break of the source interface: every new parameter has a default. The
new `AnalysisError::Cancelled` comes last; a switch that names every error
and has no default must place it where `-Werror=switch` is on. No
revision went up: every result is the same as under 0.10.0, to the last
bit (the grid, key, waveform and mix measures of 7,442 tracks compared).

### Cancelling

- `cancel()` on `Analyzer`, `BeatGridAnalyzer`, `KeyAnalyzer`,
  `WaveformMeter` and `experimental::MixMeter`, callable from any thread.
  The work in `feed()` or `finish()` stops within a fraction of a second
  (some milliseconds mostly; at worst 0.4 s, measured in the mix
  measures' finish of a long track), and `finish()` gives the new
  `AnalysisError::Cancelled`. A cancelled object is spent.
- `analyze()`, `analyzeBeatGrid()`, `analyzeKey()`, `measureWaveform()` and
  `experimental::measureMix()` take a `std::stop_token` as their last
  parameter, for the same.

### The transform cache

- `cache.hpp`: `releaseThreadCache()` frees the calling thread's transform
  cache (about 0.9 MB after a grid), `threadCacheBytes()` says what it
  holds, and `CachePolicy` on `Analyzer` and `BeatGridAnalyzer` says
  whether `finish()` keeps it for the thread's next track (the default)
  or frees it.
- The build option `MUSICANALYZE_SMALL_CACHE` keeps none: some 5 percent
  more work an analysis (4.1 to 6.0 percent more instructions on three
  tracks of 3, 4 and 10 minutes). Freeing the cache once a track costs
  some 12 million instructions, under a thousandth of an analysis.

### Using it from threads

- The documentation states the three rules (every function reentrant, an
  analyzer or meter belongs to one thread at a time, results are plain
  values) in the main page, the README and every streaming class.
- `examples/` holds one program for each way the library is used: one
  track, a collection on several threads, decoding and analyzing on two,
  cancelling from another thread, the waveform and the key. They are
  built by default where the library is the project being built
  (`MUSICANALYZE_EXAMPLES`) and run as tests, so they keep working.
- A test hands every analyzer and meter to a new thread for each
  `feed()` and for `finish()`, and finds the result the same, to the
  last bit, as the free function's on one thread.

## 0.10.0

No break of the interface. KeyRevision went up to 3: every key may
differ from 0.9.0's, and every margin does.

### The key

- The 24 keys are scored again from what is read of the whole track:
  KeyRevision 2's scores of the whole track and of its start and end, the
  bass, the triads held and the changes between them, and a small
  network's reading of the spectrum (`src/key_weights.hpp`, written by
  `tools/export_key_weights.py`). Exact on 67.2, 65.0 and 68.6 percent of
  the held-back clips of GiantSteps (302), GiantSteps MTG (575 with sure
  keys) and FMAK (2,745 songs of 17 genres), against 65.2, 64.7 and 62.9
  with KeyRevision 2. The gain is clear on FMAK only (5.8 points, 95
  percent range 4.3 to 7.2); on GiantSteps and GiantSteps MTG it is
  within what chance allows, and so is the drop on their major keys
  (39.1 percent of 46 right, against 47.8, and 42.0 of 181, against
  45.3).
- `KeyAnalysis::margin` is on another scale: the distance between the two
  best of the new scores.
- `KeyAnalysis::pitchProfile` is what the first reading of the key is made
  from, no longer all the key is decided from.
- `KeyAnalyzer` holds more, and it grows with the track: some 1.1 MB a
  minute of music, up to twice that at the peak (14 MB for four minutes,
  179 MB for 73), where KeyRevision 2 held some 1.3 MB however long. It
  takes about twice as long: on one core of an AMD Ryzen 7 3800X, 0.25 s a
  minute of music against 0.12, and 0.99 s against 0.48 for a track of
  four minutes.

## 0.9.0

One break of the interface for its names and shapes. No revision went
up: every result is the same as under 0.8.0.

### The experimental mix measures

- mix.hpp is `musicanalyze/experimental/mix.hpp`, and everything in it is
  in namespace `musicanalyze::experimental`. Nothing under `experimental`
  is covered by the stability policy.
- `experimental::mixRevision()`: the mix revision of the linked library,
  to compare stored measures with, rather than the header's
  `MixRevision`.
- `MixGridFit`'s four `refused...` bools are one `GridRefusal refusals`
  (flags, with `|`, `&`, `|=`, `hasRefusal()` and `hasAnyRefusal()`;
  `hasRefusal(refusals, GridRefusal::None)` is false, since None is no
  refusal).
- `MixMeasures`: `groove` is `std::optional<GrooveProfile>` (no more
  `hasGroove`), `kickSteady` is `isKickSteady`, `barKnown` is
  `hasDownbeat`, `beatMs` is `beatIntervalMs`.
- `GroovePicture` is `GrooveProfile`. `GrooveFit`: `compared`,
  `swingCompared`, `lowCompared` are `isCompared`, `isSwingCompared`,
  `isLowEndCompared`; `upperA`/`upperB` are `swingShareFirst`/
  `swingShareSecond`, `bassA`/`bassB` are `bassShareFirst`/
  `bassShareSecond`.
- `gridOffTheBeat()` is `isGridHalfBeatOut()`, `mixSampleRateTaken()` is
  `isMixSampleRateSupported()`, `kicksAlike()` is `areKicksAlike()`.
- `MixRate`, `MixLowestRateHz`, `MixHighestRateHz` are
  `MixWorkingSampleRateHz`, `MixLowestSampleRateHz`,
  `MixHighestSampleRateHz`.

### The grid

- `TempoRange` holds `lowestBpm` and `highestBpm` only (were `lowBpm`,
  `highBpm`, `preferWholeBpm`, `straightOnly`). The grid's shape is the
  enum `GridShape` (`FollowTempo`, `PreferWholeBpm`, `StraightOnly`,
  `StraightWholeBpm`), and the two are `GridOptions`, which `analyze()`,
  `Analyzer`, `analyzeBeatGrid()` and `BeatGridAnalyzer` take.
- `gridFromSamples()` is `analyzeBeatGrid()`; `GridAnalysis` is
  `BeatGridAnalysis`.
- `BeatGridAnalysis::followsTempo` is `shape`, a `GridShape`
  (`FollowTempo`, `StraightOnly`, or `StraightWholeBpm` where the whole
  BPM preference chose the tempo). New on it: `usualBpm` (was
  `Analysis::bpm`, which is gone), `tempoRange` (the range it was found
  in, normalized) and `revision`.
- `usableTempoRange()` is `TempoRange::normalized()`; `usualBpm()` takes
  a `std::span<const Beat>`.
- `isBeatGridSampleRateSupported()`.

### The key

- `keyFromSamples()` is `analyzeKey()`.
- `MusicalKey` holds `PitchClass tonic` and `Mode mode` (were `int tonic`
  and `bool minor`).
- `pitchPicture()` is gone. The same values are `PitchProfile` (with
  `PitchProfileOctaves`) and come on `KeyAnalysis::pitchProfile`, from
  the whole and the streaming form alike.
- `KeyAnalysis::pitchProfile` is present only where a key could be read
  (wherever `key` is); `pitchPicture()` computed a picture of any audio,
  a key in it or not.
- `KeyAnalysis::revision`; `isKeySampleRateSupported()`.

### The waveform

- `waveformFromSamples()` is `measureWaveform()`; `AudioWaveform` is
  `Waveform`.
- `Waveform::revision`; `reduceWaveform()` takes a
  `std::span<const WaveformEntry>`; `isWaveformSampleRateSupported()`.

### Everything else

- `versionNumber()`, `MUSICANALYZE_VERSION` and
  `MUSICANALYZE_VERSION_CHECK()`, to compare versions as numbers.
- `UnknownBeatInBar` names the 0 of `Beat::beatInBar`.
- Public constants are `inline constexpr` throughout.

### Calibration values no longer in the headers

The three values that place a found grid against the audio were
`inline constexpr` in grid.hpp, so a caller compiled them in and could
reason with other numbers than the linked library placed grids by. They
are now private to grid.cpp, with the same values; a change to one is a
change of `GridRevision`. How they were measured, as the headers said it:

**FollowedGridEarlierMs = 3.0.** A followed grid is given out this much
earlier than the place the onsets peak at. Calibration against rekordbox,
whose own two ways of analyzing differ by as much: measured against the
start of the hit in the audio on 100 tracks of varied music, its straight
grids sit 4.9 ms before it at the median and inside the hit on a quarter
of the tracks, its beat-by-beat grids 6.2 ms before it and inside the hit
on none. Our straight grids are 2 ms earlier than its straight ones as
they are; our followed grids were 3.4 ms later than its beat-by-beat
ones. Early is the safe side: a late grid cuts a quantized loop into the
kick. rekordbox's beat-by-beat grids are on whole milliseconds as it
means them (the section that holds the rest of each millisecond, PQT2, is
zero for nearly every beat of such a grid), so this stands as measured;
its straight grids are not, see below.

**StraightGridLaterMs = 1.2.** A straight grid that is not set on its hits
(HitBeforeTheClickMs below) is given out this much later than the place
the onsets peak at. Calibration against rekordbox's straight grids on the
tuning half of a collection of 1475 tracks: as measured, ours sit 2.2 ms
before its grids at the median, tightly (half of the tracks between 2.9
and 1.4 ms), so that the 3 ms inside which a grid counts as rekordbox's
cuts a quarter of them off. 0.7 ms later the middle track is 1.5 ms
early, nine tracks in ten are still early, and no more are late by over
3 ms than before. Those numbers were against rekordbox's beats in whole
milliseconds, and its straight grids are not on whole milliseconds: PQTZ
holds the millisecond and PQT2, in the .EXT, the thousandths of it, half
a millisecond at the mean. Against its beats to the microsecond the same
grids were 1.9 ms early at the middle and only 547 of 751 within 3 ms;
1.2 ms later puts them where the lines above say: 1.4 ms early at the
middle, nine in ten early, 591 within 3 ms.

**HitBeforeTheClickMs = 0.7** (since GridRevision 3). A straight grid is
set this much before the click of its hits: the moment the audio from 2
to 8 kHz rises fastest around a beat, where the beats of a track agree on
that moment to within 5 ms. By 5 ms at most. The onsets place a grid by
the weight of a hit, and how far that is from its click differs from one
kick to the next by a few milliseconds; rekordbox's straight grids keep
to the click. Against the tuning halves of two libraries of electronic
music, analyzed by two people's rekordbox (a collection of 1475 tracks and
a stick of 1089), the click lies at rekordbox's beat and 0.6 ms after it
at the middle track, and for half of the tracks within a quarter and a
third of a millisecond of that. A grid placed by the onsets alone is 1.4
and 0.8 ms before rekordbox's at the middle track, with half of the
tracks spread over 1.3 and 2 ms. 0.7 ms: of the 1106 straight grids
within 10 ms of rekordbox's in the two tuning halves, 787 are then within
1 ms of it, where the onsets alone put 425 there, and half of each
library's lie within 0.6 and 0.9 ms of each other; of all the grids of
the two halves 1023 are within 3 ms (979). In the halves kept aside: 785
of 1101 within 1 ms (450), and 1005 within 3 ms (992). Later than
rekordbox's are 3 in a hundred of the first library's grids (10) and 26
of the second's (30). At 0 ms, the middle of the first library, a few
more of its grids come within 3 ms and four in ten of them are late:
early is the safe side, as above. Followed grids are not set so: each of
their beats is set on its own onset.
