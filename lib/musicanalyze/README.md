<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# musicanalyze

Finds the beat grid, the tempo, the musical key and a three-band waveform
of a track from its decoded audio, and, given a grid, two measures for
finding tracks that mix well together. Written for Seabass and kept apart
from it on purpose: C++20, the standard library, and no dependency on the
rest of this repository, so another project can carry the directory as it
is.

## Where it stands

Early, and still changing. It was built for DJ music and measured mostly
on electronic dance music, against the grids and keys rekordbox gives for
the same files; the [track analysis plan](https://invent.kde.org/multimedia/seabass/-/blob/master/docs/track-analysis-plan.md)
in the Seabass repository says how it was measured, what it gets right and what it gets wrong.
Known limits:

- It does not say which beat starts the bar (`beatInBar` is 0).
- Whether a track is at a tempo or at its double is a choice more than a
  fact; a tempo range steers it, and in doubt the double is taken.
- The key is right on about two tracks in three: on keys set by people
  for two public sets of electronic music, 65 to 67 percent exact, and 69
  percent on a public set of songs of 17 genres (see the details of
  `analyzeKey()` in `key.hpp`).
- A result comes when the track has ended: this is analysis of a file,
  not beat tracking while music plays.

## Use

```cpp
#include <musicanalyze/analysis.hpp>

// Mono samples, full scale 1.0, and their rate.
const musicanalyze::Analysis found = musicanalyze::analyze(samples, 44100);

for (const musicanalyze::Beat &beat : found.grid.beats) {
    // beat.timeMs, from the first sample
}
// found.grid.usualBpm, found.grid.shape (musicanalyze::GridShape)
// found.grid.isValid(), else found.grid.error says why (musicanalyze::AnalysisError)
// found.grid.tempoRange: the range it was found in, made valid
// found.key.key (with musicanalyze::keyName()), found.key.margin
// found.waveform.entries: 150 a second, low / mid / high / overall
// found.revisions, and each part's own revision: which code made it
```

The track need not be in memory. Feed it as the decoder gives it, in
pieces of any length, and the result is the same to the last digit as
for the track handed over whole:

```cpp
musicanalyze::Analyzer analyzer(44100);
while (/* the decoder has more */) {
    analyzer.feed(piece);   // std::span<const float>, mono
}
const musicanalyze::Analysis found = analyzer.finish();
```

How the grid is looked for is a `GridOptions`: the tempo range a beat
may have, and the grid's shape (`GridShape`: follow a tempo that moves,
the default; prefer a whole BPM; straight grids only; or both). Set the
fields by name, so a field added later cannot take a number meant for
another:

```cpp
const musicanalyze::GridOptions dnb{
    .tempoRange = {.lowestBpm = 88, .highestBpm = 175},
    .shape = musicanalyze::GridShape::PreferWholeBpm,
};
const musicanalyze::Analysis found = musicanalyze::analyze(samples, 44100, dnb);
```

Each part can be called on its own, whole or in pieces:
`analyzeBeatGrid()` and `BeatGridAnalyzer` (grid.hpp), `analyzeKey()`
and `KeyAnalyzer` (key.hpp), `measureWaveform()` and `WaveformMeter`
(waveform.hpp). The headers say what each listens to and how it decides.
Each result's `error` says why there is none, as one `AnalysisError`
for every part (error.hpp); `isValid()` is the check, and
`errorString()` gives a text for a log, not for comparing.
`isBeatGridSampleRateSupported()`, `isKeySampleRateSupported()` and
`isWaveformSampleRateSupported()` answer before a file is decoded.
Decoding is the caller's: the library takes samples, not files.

## Mixing measures (experimental)

`measureMix()` and `MixMeter` (`musicanalyze/experimental/mix.hpp`, in
namespace `musicanalyze::experimental`) take two measures of a track on
a beat grid the caller gives (from the track's library, or from
`analyze()`): how long the body of the kick comes after its attack, and
a picture of the groove, five bands' rises folded onto one bar.
`areKicksAlike()` and `grooveFit()` compare two tracks by them. They are
not part of `analyze()`, and they have their own revision,
`MixRevision`, in experimental/mix.hpp. Being experimental, they are
outside the stability policy (see Versions and revisions): any version
may change them.

Both were shown to be measurable on 751 tracks of a private collection:
the kick's lag was steady through the track on 390 of them, and the
groove fit of random pairs spreads widely. Neither has been tested by
listening: nobody has yet confirmed that two tracks it says fit sound
good mixed.

Fed in pieces, a meter holds 5.3 MB a minute of music, and `finish()`
takes some 19 MB a minute at its peak; audio over half an hour is
refused, as are rates under 22050 Hz. A track of four minutes takes
about 2 s on one core.

## What it costs

Measured on one core of a desktop machine of 2024, optimized build, with
KeyRevision 2 (version 0.9.0): a track of four minutes takes about 0.65 s
for the grid, 0.45 s for the key and 0.1 s for the waveform.

Memory, fed in pieces (the peak of a process that does nothing else, at
44.1 or 48 kHz), on the same machine with version 0.9.0: about 45 MB
whatever the length, and 4.3 MB for every minute of music on top. Four
minutes: 62 MB. An hour: 308 MB. Two hours: 562 MB. At 96 kHz the first
number is some 50 MB more. Handed a whole track in one piece, the samples
themselves come on top of that, 10 MB a minute at 44.1 kHz.

KeyRevision 3 (version 0.10.0) has not been measured on that machine. On
another, an AMD Ryzen 7 3800X (one core, optimized build), it doubles
what the key costs: 0.99 s against 0.48 s with KeyRevision 2 for a track
of four minutes, and 0.25 s against 0.12 s a minute of music over 60
tracks of 0.2 to 8 minutes. The peak of the whole analysis of that
four-minute track, fed in pieces, went from 68 to 78 MB there; the key
analyzer now also holds some 1.1 MB more for every minute of music.

## The key's trained numbers

KeyRevision 3 decides with numbers fitted to keys set by people:
`src/key_weights.hpp`, some 50,000 of them. No audio, annotation or song
name is in the library. They were fitted on the tuning halves of three
public key annotation sets, with the audio each one points to:

- GiantSteps key (github.com/GiantSteps/giantsteps-key-dataset; Knees et
  al., ISMIR 2015), 604 two-minute Beatport previews. Its distribution
  states no license: it has no license file, and its README gives the
  reference only.
- GiantSteps MTG key (github.com/GiantSteps/giantsteps-mtg-key-dataset),
  the songs of confidence 2. Its distribution states no license: it has
  no license file, and its README is the title only.
- FMAK (zenodo.org/records/10719860), songs of the Free Music Archive.
  The record states its license as "Creative Commons Attribution 4.0
  International"; the audio is under each artist's own license.

`tools/` holds the code that rebuilds the header from these sets: which
songs and halves (by rule, not by list), what is read of each song, the
training and the export. See `tools/README.md`.

## Examples

`examples/` holds one small program for each way the library is used.
Each makes its own audio (`examples/demo_audio.hpp`, where a decoder of
your own goes) and runs as a test, so what it shows keeps working.
Built by default where the library is the project being built
(`MUSICANALYZE_EXAMPLES`):

- `examples/analyze_one.cpp`: one track fed in pieces, the error
  checked, the tempo, first beat and key read.
- `examples/analyze_many_threaded.cpp`: a collection on several
  `std::jthread` workers, one analyzer per track, and each worker's
  transform cache freed with `releaseThreadCache()` when it is done.
- `examples/analyze_streaming.cpp`: decoding on one thread, analyzing on
  another as the samples arrive.
- `examples/cancel_from_another_thread.cpp`: `cancel()` from another
  thread, and the stop a `std::jthread` gives `analyze()`.
- `examples/measure_waveform.cpp` and `examples/read_key.cpp`: the
  waveform and the key on a worker thread.
- `examples/analyze_wav.cpp` reads a WAV file (16-bit or 32-bit float PCM,
  plain or WAVE_FORMAT_EXTENSIBLE) and prints the tempo, the key and the
  first beats:

```sh
cmake -S . -B build && cmake --build build
build/musicanalyze_example track.wav
build/musicanalyze_example --demo     # a made-up track at 128 BPM
```

## Using it from threads

Three rules:

- Every function is reentrant: calls from several threads at once are
  safe, each on its own audio.
- An analyzer or meter belongs to one thread at a time: the one that
  feeds it and finishes it. It may be handed to another thread between
  two calls, as a thread pool does, when something orders the two
  threads between the calls: a mutex, a queue, a join or a future. One
  call merely ending before the next begins is not enough; a plain bool
  or a relaxed atomic flag is a data race. Its `cancel()` is the one call
  that may come from any thread at any time while the analyzer lives,
  but not while it is moved or destroyed.
- Results are plain values: once `finish()` or a free function has
  returned, its result may be copied, moved and read on any thread that
  is ordered after that return the same way: a join, a future or a
  mutex.

Never share one analyzer between threads: give every track its own,
made on the worker that analyzes it. Nothing of the library then needs a
lock; only the caller's own list of results does.
`examples/analyze_many_threaded.cpp` shows it:

```cpp
std::vector<std::jthread> workers;
for (unsigned w = 0; w < count; ++w) {
    workers.emplace_back([&] {
        for (std::size_t i = next++; i < tracks.size(); i = next++) {
            musicanalyze::Analyzer analyzer(sampleRateHz);  // made here, used here
            analyzer.feed(decode(tracks[i]));
            Result result{i, analyzer.finish()};
            const std::lock_guard lock(resultsMutex);       // the caller's list, not the library
            results.push_back(std::move(result));
        }
        musicanalyze::releaseThreadCache();                 // this worker is done
    });
}
```

## Units, threads and ownership

Sample rates are in Hz, the times in a result in milliseconds from the
first sample, tempo in beats per minute; the mixing measures give their
lengths in seconds (see mix.hpp). All functions are reentrant: the ones
that take a whole track (`analyze()`, `analyzeBeatGrid()`, `analyzeKey()`
and `measureWaveform()`)
keep no shared state and may be called from several threads at once. An
analyzer or meter is not thread safe: use one instance from one thread
at a time; the pieces fed to it are copied from, not kept. The grid
analysis keeps a transform cache per thread, about 2 MB at most (the
twiddles for both directions and the working rows for transforms up to
32768 values). It lives as long as the thread does, so a thread pool
keeps it. The library throws nothing of its own, only what the standard
library throws when memory cannot be had: `std::bad_alloc`, or
`std::length_error` for a size no container can hold. `reduceWaveform()`
with a huge column count is one way to ask for that, as it reserves one
entry a column. Everything the library returns is a plain
value owned by the caller. Only what is in `include/musicanalyze/` is
public; `src/` is not.

## Documentation

Every public declaration carries a doxygen comment, and
`include/musicanalyze/mainpage.dox` is the front page. Configure with
`-DMUSICANALYZE_DOCS=ON` (off by default; needs Doxygen) and build the
`musicanalyze_docs` target for HTML in `docs/api/` of the build
directory, the binary compatibility page included. Doxygen warns on every
public item without documentation, on a parameter or a return value left
out, and on a `\param` that names no parameter, and any warning fails the
target; with the tests on, `musicanalyze_api_docs_test` runs it too.

## Building it into a project

Any of:

- `add_subdirectory(musicanalyze)` and link `musicanalyze::musicanalyze`.
- Compile the files in `src/` with `include/` on the include path.
  There is no generated header and no configure step; with nothing
  defined, `MUSICANALYZE_EXPORT` is right for a static build.
- Build and install it on its own (`cmake -S . -B build && cmake --build
  build && cmake --install build`), then `find_package(musicanalyze 0.12)`
  and link `musicanalyze::musicanalyze`, or ask pkg-config for
  `musicanalyze`.

Standalone it needs CMake 3.16, a C++20 compiler and nothing else (no Qt,
no ECM); its public headers need C++20 of whoever includes them
(`std::span`, defaulted `operator==`). It is static unless asked:
`-DBUILD_SHARED_LIBS=ON` builds it shared, as a distribution does
(`libmusicanalyze.so.0.12`, see Versions and revisions), and
`MUSICANALYZE_SHARED` says the same for this library alone. A project
that carries the directory gets it static whatever its own
`BUILD_SHARED_LIBS` says, unless it sets `MUSICANALYZE_SHARED`.

The options, all `-D...=ON` or `OFF`:

| Option | Default | What |
|---|---|---|
| `MUSICANALYZE_SHARED` | `BUILD_SHARED_LIBS` standalone, `OFF` carried | a shared library |
| `MUSICANALYZE_TESTS` | `ON` standalone, `OFF` carried | the tests |
| `MUSICANALYZE_EXAMPLES` | `ON` standalone, `OFF` carried | the example programs |
| `MUSICANALYZE_INSTALL` | `ON` standalone, `OFF` carried | the install rules |
| `MUSICANALYZE_DOCS` | `OFF` | the API documentation (Doxygen) |
| `MUSICANALYZE_SMALL_CACHE` | `OFF` | keep no transform tables between tracks |

`cmake --install` puts in the library, the public headers, the CMake
package (`lib/cmake/musicanalyze/`), `musicanalyze.pc`, this README and
the changelog (`share/doc/musicanalyze/`) and the licence texts
(`share/licenses/musicanalyze/`). The four tests that analyze many
tracks' worth of audio take minutes and carry the label `slow`;
`ctest -LE slow` leaves them out.

Inside Seabass it is built by the top-level `CMakeLists.txt` and linked
into `seabass_core`, static; Seabass is its first user and reference,
and the library does not depend on it. It compiles as strict C++20
whatever the project around it uses, with every symbol hidden that the
headers do not mark `MUSICANALYZE_EXPORT` (export.hpp). A shared build
defines `MUSICANALYZE_SHARED` for itself and its users (the CMake package
and the pkg-config file pass it on) and `MUSICANALYZE_BUILDING` for its
own sources, which on Windows, with MSVC and MinGW alike, makes the mark
`__declspec(dllexport)` in the library and `__declspec(dllimport)` in
its users.

## Versions and revisions

Two things are numbered, in `include/musicanalyze/version.hpp`:

- The library's **version** (0.12.0) is about its interface. Before 1.0
  every minor version may change it; a patch version never does. The
  same holds for the binary interface: before 1.0 the SOVERSION follows
  the minor version (0.12), from 1.0 on the major version (1). Nothing
  under `experimental` (the header directory `musicanalyze/experimental/`
  and the namespace `musicanalyze::experimental`) is covered: any
  version may change it.
- A **revision** each for the grid, the key and the waveform is about
  results: it goes up with every change after which the same audio can
  give another result, and with no other. Store it beside a result and
  you know later which tracks an improved analyzer would do differently,
  and which code a wrong grid came from.
- The mixing measures keep a revision of their own, `MixRevision` in
  experimental/mix.hpp, and a guard of their own, `tests/mix_results.txt`, rather
  than a place in `Revisions` and `tests/results.txt`: they are
  experimental and change on their own, and the revisions an
  application stores beside its analyses should not move with them.

`CHANGELOG.md` says what changed in the interface with each version, and
holds the history of values that left the headers.

## Binary compatibility

The library follows KDE's binary compatibility policy;
`docs/binary-compatibility.md` says how, and lists what a change may and
may not do. In short:

- `Analyzer` is one pointer to a private part. `BeatGridAnalyzer`,
  `KeyAnalyzer`, `WaveformMeter` and `experimental::MixMeter` keep a
  fixed layout: a pointer to their state and a cancel flag, and
  `BeatGridAnalyzer` its `CachePolicy` too. Every class has its
  constructor, destructor and moves out of line, so what it points to
  can change.
- The results are plain value structs. **Adding, removing or reordering
  a member of one, or changing its type, breaks the binary interface and
  raises SOVERSION**; before 1.0 that is a minor version.
- Every enum says its underlying type and may grow at the end: handle a
  value you do not know (a `default:` branch). Flag enums are held in
  `Flags<Enum>` (flags.hpp, in the manner of QFlags) and may grow by the
  next bit; ignore a bit you do not know.
- Every public class and function carries `MUSICANALYZE_EXPORT`; nothing
  else is exported. `musicanalyze_export_lint` and `musicanalyze_abi_test`
  check what can be checked by machine.

## Tests

`musicanalyze_export_lint`, `musicanalyze_abi_test` and
`musicanalyze_flags_test` guard the binary interface (see above), and
`musicanalyze_docs_test` the documentation's contracts.

`musicanalyze_test` needs nothing but the library: it generates its own
audio, checks the interface, and compares the results with
`tests/results.txt`, which was written under the revisions it names. A
result that has changed under a revision that has not is a failure, so a
revision is hard to forget. After raising one, write the file again with
`musicanalyze_test --write tests/results.txt`. The file was written on
Linux on x86-64; each number has a little room for another compiler's
arithmetic, and if the test fails on your platform with the library
unchanged, that is worth a report.

`musicanalyze_mix_test` checks the mixing measures on audio it makes,
and holds their results to `tests/mix_results.txt` as `musicanalyze_test`
holds the analysis's to `tests/results.txt` (`--write` after raising
`MixRevision`). It makes every sound a formula of time, so one track
can be made at any rate: a kick's lag is measured where it was put, a
grid moved off the attacks or audio at another rate gives the same
result, pieces give the whole, a grid that does not fit is refused, and
grooves that interlock fit better than grooves that collide.

`musicanalyze_package_test` installs the build into a directory of its
own, checks what landed there (and, for a shared library on Linux, that
nothing outside the marked interface is exported), and builds and runs
`tests/consumer`, a small project that finds the installed library with
`find_package` and with pkg-config.

The tests in this directory are the complete gate for it: a change that
passes them, built static and built shared, is right as far as this
directory can tell. Seabass runs more (drummers who wander, tempo
ranges, tunings, sample rates) in its own suite, because they use its
generator of synthetic tracks; they test Seabass's use of the library,
and nothing here needs them.

## License

LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL,
unlike the rest of Seabass (GPL).
Every file names its license in its first lines, and the texts are in
`LICENSES/` in this directory, so a copy of the directory alone is
complete (`reuse lint` from here passes): the code is under the three
above, the build files under BSD-2-Clause, the documentation under
CC-BY-SA-4.0 and the test results under CC0-1.0.
