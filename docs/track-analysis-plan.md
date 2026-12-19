<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC0-1.0
-->

# Track analysis: plan

Seabass computes the beat grid, the waveforms and the key of a track from
its audio, so a library needs no rekordbox to be playable. This file is
the working plan; it changes as phases land.

## Rules that hold for every phase

- **A grid is a list of beats.** The analyser gives `std::vector<domain::Beat>`
  (a time per beat, a place in the bar), the shape rekordbox stores and
  `markersFromBeats()` turns into Engine markers. A constant tempo is a
  fit through that list. Grids whose tempo moves (drift, ramps, steps, a
  live drummer) are first-class from the first commit: every metric and
  every fixture set has them.
- **No whole-number BPM rule.** The tempo is written as measured.
- **The decoder timeline.** Sample 0 of a `PcmSource` is the first sample
  Qt Multimedia gives, which is Engine's timeline. A rekordbox grid is put
  on it with the existing lead-in code before anything is compared.
- **An existing grid is never replaced unasked.**
- **Analysers are domain code over the `PcmSource` port**, so their tests
  run on generated samples and link no decoder.

## Fixtures, three tiers

| Tier | What | Where |
|---|---|---|
| 1 | Generated music-like tracks with a known grid (`seabass_synth_track`), made when the test runs; a few short encoded files where a codec is the point | in the repository |
| 2 | Real analysis data without audio: rekordbox grids and every waveform section, Engine grids and overviews, de-identified | a zip on the website, fetched on request |
| 3 | Real audio | private, on the developer's machines only; never on a server |

Tier 1 covers every code path, so KDE's CI, which does not fetch tier 2,
loses accuracy evidence and no coverage.

Tier 2: `-DSEABASS_FETCH_FIXTURES=ON` downloads
`https://vizzzion.org/seabass/downloads/fixtures/<name>-<date>.zip` at
configure time into the build tree, checked against a SHA-256 pinned in
`cmake/SeabassFixtures.cmake`; `-DSEABASS_REAL_ANALYSIS_FIXTURE=<dir>`
points at an unpacked copy instead. A test that wants the data is
registered only when one of the two is given (configure names both
switches otherwise), and fails when the directory's `MANIFEST.json` is
missing or does not match.

Tier 3: `SEABASS_PRIVATE_AUDIO=<dir>`, for `tools/analysis_benchmark` only.
No test in ctest depends on it.

## Phases

1. **Benchmark and PCM source.** `domain::PcmSource`, its Qt Multimedia
   implementation, the synthetic track generator, the grid comparison
   (`domain/beat_grid_comparison.hpp`), `tools/analysis_benchmark`.
   Done when the tool reproduces the known rekordbox to Engine residuals
   on the private library copy, and a grid shifted on purpose is reported
   as exactly that shift, on constant and on moving grids.
2. **Baseline.** The method Mixxx uses (qm-dsp, its ironing) wired into
   the benchmark tool only. Numbers decide whether qm-dsp ships.
3. **Seabass's grid analyser.** Tempo curve, sample-level phase, downbeat,
   confidence. A constant fit where the track is constant, a moving grid
   where it is not.
4. **Waveforms from audio.** rekordbox's sections and Engine's overview.
5. **Key.**
6. **Writers.** Complete ANLZ files; Engine through the existing writer.
7. **Review and correction page.**
8. **Players.** One capture round.

## The grid comparison

Per pair of grids (candidate, reference), after a shift the caller gives:

- **offset**: each reference beat against the nearest candidate beat, in
  ms: the median (the systematic shift), the median absolute deviation
  around it (the scatter), the 95th percentile and the maximum of the
  absolute value;
- **hit rate** at 1, 3, 8 and 20 ms;
- **drift**: how far the candidate runs away from the reference from
  the start of the track to its end, in ms: what a tempo that is a
  little off adds up to (0.01 BPM at 128 is 28 ms after six minutes, on
  a grid whose first beats are exact). The offset is followed from beat
  to beat in stretches. A hole in the candidate, a stray beat and a
  jump of more than a quarter of a beat (a while on the off-beat) are
  not drift; the slope of the longest stretch is taken over the whole
  track. Said only at the same tempo, and when one stretch has half of
  the beats followed;
- **tempo relation**: same, half, double, two thirds, three halves, other,
  from the ratio of the local beat periods, so it holds on a moving grid;
- **bar**: by how many beats the candidate's bar is turned against the
  reference's (0 to 3), and on what share of the matched beats;
- **shape** of each grid: constant (a line through index and time leaves
  no residual above 1.5 ms; the BPM is its slope) or moving, with the
  number of straight runs and the lowest and highest local BPM;
- **cover**: the share of the reference's span the candidate has beats for.

rekordbox stores whole milliseconds; a difference under 1 ms means nothing.

## The synthetic tracks

`seabass_synth_track` (a static library for tools and tests, not shipped)
renders mono float PCM and the true grid from a `SynthTrackSpec`:

- instruments: kick, snare or clap on 2 and 4, hats, a bass line and pad
  chords in a stated key, reverb, the pad and bass ducked under the kick;
- arrangement: sections that switch instruments on and off (a drumless
  intro, a breakdown without kick, a fill);
- tempo programme: constant (whole or fractional BPM), slow drift, ramp,
  step, alternating runs, and a live drummer (hits scatter around the
  true beat; the true grid stays the smooth one);
- swing on the off-beats, a first beat that is not at sample 0, a rate of
  44.1 or 48 kHz;
- its own random generator and distributions, so one seed gives the same
  track on every platform and standard library.

Named presets cover the list above. `synth_track --preset NAME --out
x.wav --grid x.tsv` writes one for listening or for an encoder.

## Phase 2 results

Mixxx 2.5.3's method (qm-dsp from Mixxx's tree, its configuration and its
ironing ported in `tools/analysis_baseline/`), measured with
`analysis_benchmark`. Offsets are the analyser's beat minus the
reference's, in ms. `qm-raw` is the tracker's beat list as it comes,
`mixxx-constant` Mixxx's default constant grid with its BPM rounding,
`mixxx-constant-unrounded` the same without the rounding.

### Generated tracks

Against the true grid. median and scatter: the offset's median and its
median absolute deviation; then the share of true beats within 1, 3, 8
and 20 ms; the tempo relation; the found grid's shape; the mean tempo,
first beat to last, of the truth and of the found grid; the drift in ms.
The tracks are 77 to 152 seconds long.

| preset | analyser | median | scatter | 1 ms | 3 ms | 8 ms | 20 ms | tempo | shape | true BPM | found BPM | drift |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| house-124 | qm-raw | -3.7 | 3.7 | 0.11 | 0.31 | 0.68 | 0.86 | same | moving | 124.000 | 124.483 | -600.2 |
| house-124 | mixxx-constant | -3.6 | 0.0 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 124.000 | 124.000 | 0.0 |
| house-124 | mixxx-constant-unrounded | -3.6 | 1.0 | 0.00 | 0.35 | 1.00 | 1.00 | same | constant | 124.000 | 124.004 | -3.8 |
| trance-137.98 | qm-raw | +0.1 | 210.4 | 0.06 | 0.16 | 0.35 | 0.43 | same | moving | 137.980 | 138.330 | -273.8 |
| trance-137.98 | mixxx-constant | +210.4 | 3.5 | 0.00 | 0.00 | 0.00 | 0.00 | same | constant | 137.980 | 138.000 | -14.0 |
| trance-137.98 | mixxx-constant-unrounded | +216.1 | 0.6 | 0.00 | 0.00 | 0.00 | 0.00 | same | constant | 137.980 | 137.977 | +2.3 |
| drift-122 | qm-raw | -4.3 | 3.8 | 0.11 | 0.31 | 0.65 | 0.79 | same | moving | 122.047 | 122.006 | +0.5 |
| drift-122 | mixxx-constant | -71.4 | 66.3 | 0.04 | 0.11 | 0.20 | 0.30 | same | constant | 122.047 | 121.667 | +275.1 |
| drift-122 | mixxx-constant-unrounded | -24.6 | 113.3 | 0.01 | 0.12 | 0.19 | 0.25 | same | constant | 122.047 | 121.561 | +371.0 |
| ramp-100-125 | qm-raw | -4.2 | 3.9 | 0.09 | 0.25 | 0.66 | 0.85 | same | moving | 115.216 | 115.887 | -600.8 |
| ramp-100-125 | mixxx-constant | -7.3 | 41.7 | 0.01 | 0.02 | 0.40 | 0.42 | other | constant | 115.216 | 125.000 | - |
| ramp-100-125 | mixxx-constant-unrounded | -6.9 | 40.4 | 0.01 | 0.01 | 0.40 | 0.42 | other | constant | 115.216 | 124.994 | - |
| step-120-126 | qm-raw | -3.3 | 4.0 | 0.14 | 0.38 | 0.64 | 0.86 | same | moving | 124.218 | 124.708 | -594.8 |
| step-120-126 | mixxx-constant | -6.2 | 71.4 | 0.00 | 0.00 | 0.32 | 0.35 | other | constant | 124.218 | 120.000 | - |
| step-120-126 | mixxx-constant-unrounded | -6.1 | 72.8 | 0.00 | 0.00 | 0.32 | 0.34 | other | constant | 124.218 | 119.996 | - |
| alternating-127.5-128 | qm-raw | -2.3 | 227.6 | 0.03 | 0.12 | 0.31 | 0.43 | same | moving | 127.715 | 128.048 | -297.2 |
| alternating-127.5-128 | mixxx-constant | -200.8 | 19.2 | 0.00 | 0.00 | 0.00 | 0.00 | same | constant | 127.715 | 127.667 | +74.8 |
| alternating-127.5-128 | mixxx-constant-unrounded | -206.4 | 17.2 | 0.00 | 0.00 | 0.00 | 0.00 | same | constant | 127.715 | 127.684 | +61.1 |
| live-drummer-96 | qm-raw | -1.8 | 4.4 | 0.12 | 0.39 | 0.74 | 0.99 | same | moving | 96.151 | 96.173 | +1.7 |
| live-drummer-96 | mixxx-constant | +1.1 | 101.7 | 0.03 | 0.09 | 0.23 | 0.32 | same | constant | 96.151 | 95.333 | +834.8 |
| live-drummer-96 | mixxx-constant-unrounded | +0.2 | 99.7 | 0.03 | 0.12 | 0.23 | 0.32 | same | constant | 96.151 | 95.316 | +855.2 |
| breakbeat-swing-132 | qm-raw | -1.2 | 3.8 | 0.13 | 0.38 | 0.75 | 0.81 | same | moving | 132.000 | 131.705 | +280.3 |
| breakbeat-swing-132 | mixxx-constant | -2.3 | 0.0 | 0.00 | 1.00 | 1.00 | 1.00 | same | constant | 132.000 | 132.000 | 0.0 |
| breakbeat-swing-132 | mixxx-constant-unrounded | -2.2 | 0.3 | 0.00 | 1.00 | 1.00 | 1.00 | same | constant | 132.000 | 131.999 | +1.0 |
| long-breakdown-126 | qm-raw | -3.4 | 6.2 | 0.08 | 0.21 | 0.48 | 0.60 | same | moving | 126.000 | 126.315 | -587.7 |
| long-breakdown-126 | mixxx-constant | -3.9 | 0.0 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 126.000 | 126.000 | 0.0 |
| long-breakdown-126 | mixxx-constant-unrounded | -3.9 | 0.1 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 126.000 | 126.000 | +0.5 |
| drumless-intro-128 | qm-raw | -3.7 | 8.6 | 0.07 | 0.17 | 0.39 | 0.53 | same | moving | 128.000 | 125.986 | +289.8 |
| drumless-intro-128 | mixxx-constant | -5.3 | 0.0 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 128.000 | 128.000 | 0.0 |
| drumless-intro-128 | mixxx-constant-unrounded | -2.4 | 3.5 | 0.15 | 0.43 | 0.90 | 1.00 | same | constant | 128.000 | 128.020 | -14.0 |
| house-124-48k | qm-raw | -3.2 | 3.5 | 0.14 | 0.33 | 0.72 | 0.85 | same | moving | 124.000 | 124.479 | -600.2 |
| house-124-48k | mixxx-constant | -3.3 | 0.0 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 124.000 | 124.000 | 0.0 |
| house-124-48k | mixxx-constant-unrounded | -3.3 | 0.1 | 0.00 | 0.00 | 1.00 | 1.00 | same | constant | 124.000 | 124.000 | +0.4 |
| halftime-174 | qm-raw | +1.3 | 172.4 | 0.07 | 0.20 | 0.43 | 0.50 | half | moving | 174.000 | 87.018 | - |
| halftime-174 | mixxx-constant | +341.7 | 0.0 | 0.00 | 0.00 | 0.50 | 0.50 | half | constant | 174.000 | 87.000 | - |
| halftime-174 | mixxx-constant-unrounded | +0.1 | 172.4 | 0.10 | 0.25 | 0.50 | 0.50 | half | constant | 174.000 | 87.011 | - |

What the table says:

- Where the track is constant and the kick carries the beat (house,
  breakbeat, long breakdown, drumless intro, 48 kHz), the constant grid
  has the right tempo, rounded to the whole BPM, and sits 2 to 5 ms
  early: inside the tracker's 11.6 ms step, never under 1 ms.
- The raw tracker keeps the tempo but loses the phase for whole
  sections: it slides onto the off-beat in a breakdown and back (house-124:
  beats 96 to 125 are up to half a beat out), so 14 to 57 percent of its
  beats are more than 20 ms out even on a constant track.
- When the off-beat wins the longest constant region, the constant grid
  is half a beat out for the whole track (trance-137.98 at +210 ms,
  alternating-127.5-128 at -201 ms) while reporting the same tempo.
- A moving tempo (drift, ramp, step, a live drummer) is not followable
  with one constant grid by construction: the longest region's tempo is
  taken (125 for the ramp, 120 for the step).
- Half-time drum and bass is read at half the tempo (87 BPM) by all
  three.
- The rounding moves the 137.98 BPM track onto 138.000, a whole-number
  answer for a fractional track: 14 ms of drift in 97 seconds, where
  the unrounded 137.977 drifts 2.
- The raw tracker has more beats than the track: 228 for the 224 of
  house-124. Before the breakdown it runs fast for five beats (441 ms
  apart for 484), which puts it on the off-beat; after it, it runs fast
  for five more and is on the beat again, one beat ahead. Its drift of
  about 600 ms there is that beat (a step in the offset is read a
  quarter large), on ramp-100-125, step-120-126 and long-breakdown-126
  too; about half a beat on four more presets. Only on the two tracks
  with no breakdown and a tempo that moves slowly (drift-122,
  live-drummer-96) does it keep count.

Key (`qm-key` against the preset's stated key): right on the two major
presets ramp-100-125 (D) and drumless-intro-128 (G); every minor preset
comes back as its relative major (A minor as C, C minor as E flat,
G minor as B flat, F minor as A flat, D minor as F), and E major as its
relative C sharp minor.

### Real music

rekordbox's grids are the reference here, and they are its automatic
analysis, not corrected by hand: a difference can be rekordbox's error.
Truth exists only for the generated tracks. The audio is private (tier
3); what is written here is numbers.

#### The collection: 1475 tracks

A rekordbox collection of mostly house and techno, analysed by
rekordbox 7.2.18 in its normal mode: 1312 MP3 and 163 M4A files, every
rekordbox grid constant, 90.4 percent of them at a whole-number tempo
(within 0.005 BPM). `analysis_benchmark audio <track list> --analyser all
--half all --jobs 14`, 13 minutes. Both halves: these are the baseline's
figures and nothing was tuned on them.

One outcome a track, the first that holds:

| outcome | qm-raw | mixxx-constant | mixxx-constant-unrounded |
|---|---|---|---|
| another tempo (half, double, two thirds, other) | 25 (1.7 %) | 29 (2.0 %) | 29 (2.0 %) |
| the same tempo, half a beat out | 299 (20.3 %) | 606 (41.1 %) | 608 (41.2 %) |
| on the beat, more than 10 ms from rekordbox | 137 (9.3 %) | 68 (4.6 %) | 64 (4.3 %) |
| within 10 ms, drifts more than 10 ms | 721 (48.9 %) | 40 (2.7 %) | 183 (12.4 %) |
| within 3 ms, no such drift | 137 (9.3 %) | 351 (23.8 %) | 267 (18.1 %) |
| 3 to 10 ms, no such drift | 156 (10.6 %) | 381 (25.8 %) | 324 (22.0 %) |

"Half a beat out" is a median offset of more than three tenths of a
beat. The three things scored apart:

- **Spread between tracks** (mixxx-constant, the 840 tracks on the
  beat): the median offset is 3.0 ms early, half of the tracks between
  4.3 and 1.6 ms early, nine in ten between 13.4 ms early and 3.9 ms
  late. 87 percent are early. Late by more than 3 ms: 47 tracks (3.2
  percent of all), by more than 10 ms: 21.
- **Drift over the track** (the 1446 tracks at rekordbox's tempo):
  with the rounding the median is 0.6 ms, within 3 ms on 88.7 percent,
  within 10 ms on 92.5; without it the median is 5.6 ms, within 3 ms on
  29.1 percent, within 10 ms on 70.5. The raw tracker: median 313 ms,
  within 10 ms on 29.3 percent.
- **Gross errors**: the first two rows of the table.

The tempo itself, against rekordbox's, on those 1446 tracks:

| within | mixxx-constant | mixxx-constant-unrounded |
|---|---|---|
| 0.001 BPM | 79.0 % | 13.2 % |
| 0.005 BPM | 92.9 % | 77.4 % |
| 0.01 BPM | 94.7 % | 89.5 % |
| 0.05 BPM | 97.9 % | 98.0 % |

A track of the median length (334 seconds) at 128 BPM drifts 10 ms at
0.004 BPM. On the 130 of them whose rekordbox tempo is not a whole
number, the drift stays within 10 ms on 37.7 percent with the rounding
and on 41.5 without.

Key (`qm-key` against rekordbox's): the same on 53.6 percent; the
parallel key on 9.4, a fifth down on 8.2, the relative key on 4.9, a
fifth up on 3.7, something else on 20.1.

What it says:

- The phase is the main error, not the tempo: two tracks in five are
  half a beat from rekordbox with a constant grid, one in five with the
  raw beats. Who is right is not known yet; the next step measures the
  audio at both grids on every one of them.
- Where the phase agrees the grid is early by 3 ms, and tightly so. A
  constant brings the median to rekordbox's; early is the safe side (a
  late grid cuts a quantised loop into the kick).
- The method does not measure the tempo well enough to leave it
  unrounded: 0.002 BPM off at the median, 0.011 at the ninth decile,
  against the 0.004 that 10 ms needs. Rounding to the whole number
  repairs that on this collection, nine tenths of which is at a whole
  number, and helps nothing on the tracks that are not. The rule above
  (no whole-number rule) stands as decided; what the numbers ask for is
  a tempo measured over the whole track to a few thousandths, and
  rounding only where the measurement cannot tell the two apart.
- The raw tracker loses count: of the 1443 tracks it covers from end
  to end, 271 have rekordbox's number of beats. Its drift is beats
  gained or lost on the way, as on the generated tracks, not a tempo
  that is off. This tracker's beat list is not usable as a grid without
  a fit on top.

#### Who is right, half a beat apart

On the 606 tracks where mixxx-constant has rekordbox's tempo and sits
half a beat from it, the audio was asked where the kick is. The band
from 30 to 120 Hz, its envelope, the rises of the envelope; these folded
onto one beat of rekordbox's grid, 32 beats at a time. Each block of 32
with bass in it votes for the place in the beat where its rises peak:
within an eighth of a beat of rekordbox's beat, within an eighth of
ours, or neither. Two thirds of the blocks decide a track.

What the measure is worth was looked at first:

- On the twelve generated tracks, the true grid against a grid half a
  beat from it: right on eleven. Wrong on breakbeat-swing-132, where the
  kick is not on every beat and the low band peaks between the beats:
  the measure holds for a kick on every beat and for nothing else.
- On the 772 tracks of the collection where the two grids agree within
  10 ms, rekordbox's beat against the place half a beat from it:
  rekordbox's beat on 586 (75.9 percent), unclear on 137 (17.7), half a
  beat away on 49 (6.3). So about one answer in sixteen goes against
  two analysers that agree.

On the 606:

| the kick is | tracks |
|---|---|
| on rekordbox's beat | 411 (67.8 %) |
| unclear | 138 (22.8 %) |
| on ours | 57 (9.4 %) |

The 9.4 percent for our grid is little more than what the measure gets
wrong on its own (6.3). On the tracks half a beat apart rekordbox has
the kick and the method has the place between: the phase is picked
wrong, on two tracks in five of this collection. That is the first
thing the analyser has to do better, and the low band is where to look.

The worklist (every track that differs, by kind, with this verdict, by
row id) is kept beside the private audio, not here.

#### The variety list: 110 tracks

114 files in 21 groups picked for what breaks an analyser: live
drummers, breakbeat, garage, drum and bass, half-time, hip-hop, reggae,
odd metres, tempo changes, no drums, jazz, very fast, very slow, long
breakdowns. 98 FLAC at 44.1 kHz, 7 second copies at 48 kHz, 9 MP3. Four
are the wrong recording and are left out. rekordbox 7.2.18 analysed
them twice: in its normal mode (one constant tempo a track; 105 of the
files, one without a grid) and in its dynamic mode (all of them, tempo
between 70 and 180 BPM).

rekordbox against itself, on the 101 files that have both grids:

- another tempo on 19, ten of them half or double;
- of the other 82, half a beat apart on 7;
- the dynamic grid is 5 ms earlier than the normal one at the median,
  and nine beats in ten are within 10 ms of each other on 3 tracks;
- in dynamic mode no grid is a line within 1.5 ms, the drum machines'
  included: every one of them is a moving grid by the comparison's test.

So on this music rekordbox is no reference to 3 or to 10 ms: its own
two answers are further apart than that. What it can give is the tempo
and the side of the beat where both answers agree, on 75 tracks.

The baseline against each, one outcome a track:

| outcome | mixxx-constant, normal | mixxx-constant, dynamic | qm-raw, normal | qm-raw, dynamic |
|---|---|---|---|---|
| tracks | 104 | 110 | 104 | 110 |
| another tempo | 24 | 22 | 26 | 20 |
| the same tempo, half a beat out | 8 | 6 | 7 | 8 |
| on the beat, more than 10 ms off | 27 | 22 | 27 | 8 |
| within 10 ms, drifts more than 10 ms | 26 | 35 | 28 | 25 |
| within 10 ms, no such drift | 19 (18.3 %) | 25 (22.7 %) | 16 (15.4 %) | 49 (44.5 %) |

The key is rekordbox's on 43.3 and 46.4 percent. The collection
flatters the method (49.6 percent within 10 ms and steady): it is the
music the method was made for. The raw beats are nearer the dynamic
grid than the constant grid is, which says the two follow the same
onsets, not that either is right.

## What the literature says

Read for the two errors that would not yield to tuning: a tempo taken
for its half or double, and the beat taken for the beat between.

- **A tempo or its double is not in the audio alone.** Percival and
  Tzanetakis (2014) score tempo candidates with pulse trains much as
  the analyser folds the track, and find their raw answer right on 52
  percent of 4011 files, half the true tempo on 33 and double on 5. An
  oracle that knew when to double would reach 85. Their best decider is
  a threshold (double anything under 71.9 BPM, 78 percent right); a
  support vector machine on three features of the tempo histogram does
  no better (76). Schreiber and Mueller (2017) treat it as
  classification after the fact, with a random forest on a
  "log beat spectrum" in five frequency bands plus spectral and
  temporal flatness, trained on a separate collection; it lifts their
  own estimator from 69 to 77 percent. Both need labelled tracks by the
  thousand, and the classifier is specific to the estimator it corrects.
- **DJ software settles it with a setting.** Gaertner (2013) compared
  Traktor, Serato Scratch Live, Cross, Torq and Virtual DJ with
  academic trackers on 2324 club tracks. Cross and Scratch Live offer
  only tempo ranges of exactly one octave (75 to 150, 68 to 135), "a
  simple but working approach"; Traktor offers nine such and one wide
  range, and restricted to 68 to 135 it had the tempo right on 90
  percent of the tracks against 78 when allowed 60 to 200, "which
  shows that automatically picking the right tempo octave is still an
  open issue". rekordbox has the same
  setting; the references here were made with 70 to 180, which is more
  than an octave and leaves 70 to 90 against 140 to 180 to rekordbox's
  own judgement. That is where the analyser disagrees with it.
- **Which moment is the beat depends on the genre.** Laroche (2003)
  measured the energy at the beat, the half beat and the quarter beats
  on tracks with known grids: the beat collects the most everywhere
  except in reggae, whose half beat is "often stronger than the
  downbeat" (snare and guitar chords), and Latin music, whose third
  quarter beat is. He weights a template 1 on the beat, 0.65 on the
  half beat, 0.2 on the quarters. Hockman, Davies and Fujinaga (2012),
  for jungle and drum and bass, sum the five lowest of 40 bands of an
  onset function because "drum types found at downbeats are likely to
  be kick drums": the same reasoning as leaving out the band above
  5 kHz here.
- **The state of the art is a neural network at 20 ms.** "Beat This!"
  (Foscarin, Schlueter, Widmer, 2024; code and weights under the MIT
  licence) reaches 89 percent beat F1 on GTZAN with 2 or 20 million
  parameters and gives a value every 20 ms, picked to the frame. That
  is seven times coarser than the 3 ms this plan counts as matching
  rekordbox, so it cannot place a grid, but it can say which side of
  the beat and which octave: a third opinion for the tracks on which
  the analyser and rekordbox differ. A 2026 failure analysis of such
  trackers ("The SMC Blind Spot") finds them "confident but wrong" on
  expressive music, with octave errors on 8 percent of a hard set.
- **Small timing errors are a matter of sampling.** Laroche again: the
  beat slightly off "can be minimized to an arbitrary level if the
  energy flux signal is sampled fast enough"; the tempo and the
  subdivision are the errors that matter. That matches what was found
  here: the offset is a calibration, the gross errors are the work.

What follows for the analyser: a tempo range as a setting, as
rekordbox and every DJ program has it, since the audio will not say;
a classifier for the octave only with far more labelled varied music
than the 54 tuning tracks there are; and a neural tracker run beside
the benchmark as a third opinion, not shipped.

Sources: Percival and Tzanetakis, "Streamlined Tempo Estimation Based
on Autocorrelation and Cross-correlation With Pulses", IEEE/ACM TASLP
22(12), 2014. Schreiber and Mueller, "A Post-Processing Procedure for
Improving Music Tempo Estimates Using Supervised Learning", ISMIR 2017.
Gaertner, "Tempo Detection of Urban Music Using Tatum Grid Non-Negative
Matrix Factorization", ISMIR 2013. Laroche, "Efficient Tempo and Beat
Tracking in Audio Recordings", JAES 51(4), 2003. Hockman, Davies and
Fujinaga, "One in the Jungle: Downbeat Detection in Hardcore, Jungle,
and Drum and Bass", ISMIR 2012. Foscarin, Schlueter and Widmer, "Beat
This! Accurate Beat Tracking Without DBN Postprocessing", ISMIR 2024,
arXiv 2407.21658. Ahn, Hwang and Jung, "The SMC Blind Spot", arXiv
2605.12287, 2026.

## The tempo range

The analyser takes a tempo range (`TempoRange` in
`lib/musicanalyze`, `grid.hpp`; `--tempo-range LOW-HIGH` in the
benchmark), as rekordbox does with its "BPM range". A tempo found
outside it is taken as its double or half inside it. The default is
rekordbox's default, 70 to 180, with which every reference grid here was
made. The setting has no place in the app yet: the analyser is not
wired into it. When it is, the ranges to offer are rekordbox's: 45-90,
58-115, 68-135, 70-180, 78-155, 88-175, 98-195.

- A range narrower than an octave is widened at the top to one
  (rekordbox's own are a hair under: 88 to 175), and both ends have half
  a percent of room, so that a track at 70.00 BPM is at 70 in a range
  from 70. Ranges are kept between 40 and 240 BPM. The benchmark prints
  the range a run was made with.
- Where the range has room for a tempo and its double, the one nearer
  128 BPM is preferred, as before. Not the one nearer the middle of the
  range: with the preference around 112 BPM (the middle of 70 to 180),
  29 tracks of the tuning half of the collection came out at another
  tempo than rekordbox's for 7, and 40 of the 110 of varied music for 29.
- In a range of one octave nothing is preferred. On real music that is
  a draw at 88 to 175 (below); in a range far from 128, such as 45 to
  90, a preference for 128 would take 90 over 60 on nearness alone.

What a range of one octave is worth, measured by running both sets with
88 to 175 and counting a tempo as right when it is rekordbox's brought
into the same range by octaves. That is what rekordbox would presumably
give with that setting; it was not run with it.

| | 70 to 180 (default) | 88 to 175 |
|---|---|---|
| Tuning half of the collection, 751 tracks: tempo right | 744 | 749 |
| Varied music, 110 tracks: tempo right | 81 | 91 |

With 128 preferred inside 88 to 175 as well: 747 and 93, two fewer and
two more.

A weakness seen while writing the tests, not yet measured on music:
every band counts alike in the onset function, however quiet, so a kick
that lives in one band with a faint figure every beat and a half in
three others comes out at two thirds of its tempo. Real kicks are in
every band, and of 751 collection tracks one comes out at two thirds;
of the 110 varied ones, four.

## Against Engine DJ

Engine DJ Desktop analysed the same 114 files of varied music; its
grids were read out of a copy of its database and scored with
`analysis_benchmark grids`. It gave every one of them a single straight
grid (two markers). Against rekordbox's Dynamic grids, 110 tracks, one
outcome a track:

| | Engine DJ | rekordbox Normal (101) | Seabass |
|---|---|---|---|
| Within 3 ms, steady | 10 | 10 | 33 |
| 3 to 10 ms, steady | 18 | 16 | 15 |
| Within 10 ms, drifts over 10 ms | 18 | 19 | 28 |
| On the beat, over 10 ms off | 33 | 30 | 4 |
| Half a beat out | 2 | 7 | 1 |
| Another tempo | 29 | 19 | 29 |
| Nine in ten of rekordbox's beats within 10 ms | 3 | 3 | 11 |
| Half of rekordbox's beats within 10 ms | 36 | 36 | 62 |

On the tracks at rekordbox's tempo and on its beat, Engine's grid is
4.3 ms late at the median and anywhere between 26 ms early and 39 ms
late (5th to 95th percentile); ours is 1.2 ms late, between 5 early and
7 late. On the tempo the table is not fair to Engine: it was run with a
tempo range of 78 to 155 (read from its settings afterwards), rekordbox
and Seabass with 70 to 180, and 18 of the 110 tracks have a rekordbox
tempo outside 78 to 155. Of Engine's 29 tracks at another tempo, 14 are
those, an octave apart: the range speaking. On equal terms, with Seabass
run with 78 to 155 as well and a tempo counted right when it is
rekordbox's brought into that range by octaves, Engine has the tempo
right on 97 of 110 and Seabass on 92; 10 tracks are wrong in both.
Seabass run with that range has Engine's tempo on 91 of 110. So on
the tempo of varied music Engine is ahead by five tracks, and where the
beats are set it is behind.

Against rekordbox's Normal grids (101 tracks), which are straight like
Engine's: within 10 ms and steady Engine 18, Seabass 22; another tempo
24 and 29; half a beat out 9 and 7. Seabass against Engine itself: the
same tempo on 79 of 110, within 10 ms and steady on 34.

Engine is a third opinion here and not a reference: what it shows is
that on this music two commercial analysers agree with each other no
better than ours agrees with either.

## A third opinion: Beat This!

The neural tracker of "What the literature says" was run over both
sets (a private environment beside the benchmark; nothing of it is in
the app). It places beats to 20 ms on another decoder's timeline, so it
says whose tempo and whose beat it has, never whose milliseconds: a
grid has its opinion when the tempo is the same and over six in ten of
its beats are within a fifth of a beat of the grid's.

How far its word goes, on the tuning half of the collection (751
tracks):

- Where Seabass and rekordbox agree (671 tracks), it is with both on
  662 and with neither on 9.
- Where Mixxx's method is half a beat from rekordbox (317 tracks), it
  is with rekordbox on 288, with Mixxx on 21, with neither on 8. So it
  does not lean away from rekordbox.
- Where Seabass is half a beat from rekordbox (33 tracks), it is with
  Seabass on 28, with rekordbox on 3, with neither on 2.
- Where Seabass has another tempo (7 tracks), it has rekordbox's tempo
  on 5 and ours on none.

Read together: on some 25 tracks of 751 rekordbox itself has the grid
between the beats, and those are most of what is left of "half a beat
out"; on the tempo rekordbox is right and we are not. On the varied
music (110 tracks, another tempo on 29) it has rekordbox's tempo and
beat on 14 of the 29, ours on 3, neither on 11.

None of this moves a number: rekordbox stays the reference in every
table. The tracks where the audio sides with our grid (the kick band
and this tracker for those half a beat out, the start of the hit for
those over 10 ms off: 46 of the 91 that differ on the tuning half) are
listed with pictures for Sebastian to hear and approve or not; the list
is with the private audio.

## More music, and what it showed

Two more sets came on 24 November, both analysed by rekordbox in its
Dynamic mode with the range 70 to 180, and split into halves like the
others; only the tuning halves have been run.

- **The second playlist**: 233 files of the 226 tracks asked for to fill
  what the first lacked (music that can be read at two tempos, drummers,
  tempo changes, threes, and what a DJ plays that the collection has
  little of); 126 scored tracks in the tuning half.
- **CD rips**: 731 files, up to three albums of each of 326 artists,
  picked by a rule and not by ear: rock, electronic, pop, hip-hop, jazz.
  368 in the tuning half.

With the analyser as it stood (the tempo range commit), the CD rips
were the worst it had met: another tempo than rekordbox's on 114 of
368, where the raw tracker of the Mixxx baseline has 60. Most of the
114 were at four thirds or two thirds of rekordbox's tempo, and every
one of those on a track whose tempo wanders by over a percent (5th to
95th percentile of the local period); not one on a track that holds.
The cause: a drummer who wanders smears the fold of the whole track at
every period alike, the candidates' folds come out nearly as flat as
each other, and the preference for 128 BPM decides alone.

Two changes followed.

- **The tempo's candidates are compared window by window**: every 8 s
  of the track folded at a period of its own within 5 percent of the
  candidate's, and the mean of those folds' peaks. One half of each
  window says where the peak is and the other how high it is there,
  because the highest point of a fold of few beats is partly chance,
  more so the fewer the beats, and a plain window peak had the slower
  candidates win (seven tracks of the CD rips went from right to half).
  Taking the wandering out of the track first, by the tempo curve, and
  then folding the whole of it was tried and did nothing.
- **A drummer is followed by a path, not by windows**: the beats as the
  path through the onset function that scores best with steps near the
  tempo curve's period (Ellis, "Beat Tracking by Dynamic Programming",
  2007), stretches with nothing to go by spaced evenly with as many
  beats as the curve says, each beat then set on its own onset as
  before. Only where the curve says the tempo wanders by over a percent.
  For every followed track it was better still on the CD rips (154
  within 10 ms and steady for 144) and worse on the collection: on a
  drum machine's track the path leaves the beat for whatever is
  loudest and sits between the beats for whole sections, and 15 of the
  72 grids Sebastian had approved (below) came out as another grid.
  Two other tests for "drummer or machine" (how well a straight grid
  fits the path's sure beats; how sure the window follower is of
  itself) told the two apart no better than the curve.

Tuning halves, before and after (tempo range commit; these two
changes):

| | Another tempo | Within 10 ms, steady |
|---|---|---|
| Collection, 751 | 7; 6 | 660; 659 |
| First variety list, 110 | 29; 26 | 48; 54 |
| Second playlist, 126 | 36; 31 | 58; 64 |
| CD rips, 368 | 114; 86 | 127; 144 |

On the CD rips half of rekordbox's beats are within 10 ms of ours on
52 percent of the tracks (45 before; the Mixxx raw tracker 60), nine in
ten on 9 percent (the raw tracker 2). The raw tracker still has the
tempo on more of them (301 of 369 for 278): on rock we are behind it
there and ahead of it in where the beats are set.

In the tests: a drummer who speeds up and slows down among notes off
his grid (the tempo by windows, and the path), and a drum machine with
loud stabs between the beats for sections (the windows, not the path).
Two rules have no test that turns red without them and rest on the
music alone: the two halves of a window checking each other, and the
15 ms over which the path takes its onsets.

## Sebastian's decisions on the tracks that differ

Every one of the 91 tracks of the collection's tuning half on which
the analyser's grid differed from rekordbox's (half a beat out, over
10 ms off, a drift, another tempo) was put before Sebastian as
pictures of the audio under both grids, with an answer to tick. The
answers are kept by row id with the private audio's notes.

| | Ours | Both fine | rekordbox | Neither | Cannot tell |
|---|---|---|---|---|---|
| Half a beat out, 33 | 28 | 1 | 3 | 0 | 1 |
| Over 10 ms off, 40 | 31 | 0 | 4 | 4 | 1 |
| Drifts, 11 | 9 | 0 | 1 | 1 | 0 |
| Another tempo, 7 | 3 | 0 | 3 | 1 | 0 |

With rekordbox or approved, the analyser of the tempo range commit:
732 of 751 (97.5 percent); with the two changes above 730, one
approved grid lost (a track at another tempo than rekordbox's whose
tempo the window comparison now reads as rekordbox does). An approval
counts for a run only while it has the grid he saw: the same kind of
difference, the median within 3 ms, a drift within 10 ms. rekordbox
stays the reference in every table; the approved tracks are counted in
a row of their own.

What the pictures taught. The first two pages drew envelopes smoothed
at 60 Hz with no delay, which draws a hit that starts at 0 with its
level peaking at 0 and its rise peaking 8 ms before: "the grid belongs
at the foot of the rise" was 10 to 15 ms early there, and his answers
on the tracks over 10 ms off stood at 14 to 11. Drawn again from the
audio with nothing smoothed (the size of the analytic signal of each
band, laid over itself at every beat, seven pixels a millisecond, where
a hit leaves the floor within a millisecond of its start) they are 31
to 4. A reading rule for a picture is to be checked by putting a known
signal through the picture's own processing first.

Two witnesses beside him on the tracks half a beat apart: Beat This!
(ours on 28 of 33, rekordbox's on 3) and Denon's players (below: ours
on 16 of the 17 they have analysed, rekordbox's on none).

### The CD rips, and two grids of the collection that came out anew

On 24 November he looked at the tracks of the CD rips' tuning half that
the analyser of 373e328e has at another tempo than rekordbox's Dynamic
grid (86) or half a beat out (11), with the track laid over itself at
each grid's beats and three strips of eight beats, and answered for 95.

| How our grid stands to rekordbox's | Ours is right | rekordbox is right | He could not tell |
|---|---|---|---|
| Half its tempo | 21 | 5 | 2 |
| Double its tempo | 2 | 4 | 0 |
| Two thirds | 5 | 4 | 0 |
| One and a half times | 4 | 2 | 2 |
| Three quarters | 1 | 0 | 0 |
| Four thirds | 4 | 1 | 0 |
| A few percent apart | 11 | 4 | 1 |
| No simple relation | 5 | 1 | 5 |
| The same tempo, half a beat out | 10 | 1 | 0 |
| All | 63 | 22 | 10 |

So on this music a grid that differs from rekordbox's is ours to keep
on two tracks in three, and rekordbox's Dynamic analysis is no truth
for rock: with rekordbox or approved, the analyser is right on 207 of
the 368 tracks (144 within 10 ms and steady, 63 approved), and
rekordbox itself, taken as right wherever he did not say otherwise, on
295. The tracks over 10 ms off (33) and those that drift (94) he has
not looked at.

Where one tempo is double the other he chose the slower one on 25 of
32 tracks, between 70 and 92 BPM, and the faster one, between 155 and
179, on 7: rekordbox counts this music twice as fast as he would mix
it more often than we count it too slow. Beat This is no judge here:
of the 38 tracks at another tempo on which it has rekordbox's tempo he
gave 20 to ours and 15 to rekordbox.

What is left for the analyser on this set: 21 tracks at a wrong tempo
(5 at half, 4 at double, 4 at two thirds, 2 at one and a half times,
1 at four thirds, 4 a few percent off, 1 other) and 1 half a beat out.

Of the collection, two tracks had come out of that analyser with a grid
he had not seen: one at double rekordbox's tempo, and one he had
approved at another tempo that is now at rekordbox's tempo and half a
beat out. He approved both: with rekordbox or approved the collection
stands at 732 of 751 again, 73 of them approved, and what is left is
the 19 tracks of before (rekordbox right on 11, neither on 6, undecided
on 2).

### The second playlist

The same evening, the same pictures, for all 36 tracks of the second
playlist's tuning half at another tempo than rekordbox's (31) or half
a beat out (5).

| How our grid stands to rekordbox's | Ours is right | rekordbox is right | He could not tell |
|---|---|---|---|
| Half its tempo | 14 | 4 | 0 |
| Double its tempo | 2 | 0 | 0 |
| Two thirds | 2 | 2 | 0 |
| One and a half times | 1 | 0 | 0 |
| Four thirds | 0 | 1 | 0 |
| A few percent apart | 0 | 0 | 1 |
| No simple relation | 1 | 2 | 1 |
| The same tempo, half a beat out | 2 | 2 | 1 |
| All | 22 | 11 | 3 |

With rekordbox or approved the analyser is right on 86 of the 126
tracks (64 within 10 ms and steady, 22 approved); rekordbox itself,
taken as right wherever he did not say otherwise, on 101. Where one
tempo is double the other he again chose the slower one, between 80
and 89 BPM, on 14 of 20 tracks. Left for the analyser: 9 tracks at a
wrong tempo (4 at half, 2 at two thirds, 1 at four thirds, 2 other)
and 2 half a beat out.

### The first variety list

And all 27 tracks of the first variety list at another tempo than
rekordbox's (26) or half a beat out (1): ours is right on 15, both
grids are fine on 3, rekordbox's is right on 5, undecided on 4. With
rekordbox or approved the analyser is right on 72 of the 110 tracks
(54 within 10 ms and steady, 18 approved); rekordbox itself on 91.
Left for the analyser: 5 tracks at a wrong tempo (2 at half, 1 at
double, 2 with no simple relation).

Over the three sets of varied music that makes 160 tracks looked at,
of which ours is right or as good on 103, rekordbox's on 38, and 17
undecided; two were not answered.

### Drum and bass, corrected

The tables above are as he ticked them. Asked afterwards about the
drum and bass tracks, which he had given to our 87 BPM, he said that
drum and bass belongs at the faster tempo. Six tracks change to
rekordbox's grid: four of the second playlist and two of the first
variety list (one of them undecided before). That leaves the second
playlist at ours 18, rekordbox 15, undecided 3 (with rekordbox or
approved 82 of 126, rekordbox itself 105), and the first variety list
at ours 14, both 3, rekordbox 7, undecided 3 (71 of 110, rekordbox
itself 93); over the three sets ours is right or as good on 98 and
rekordbox's on 44.

Which of two tempos an octave apart he wants is not in the accents:
on the 62 such tracks, how unlike the odd and the even beats of the
faster grid are, and whether the pattern repeats every two or every
four of them, in three bands, tell his choice apart no better than
"always the slower one". What he wants goes by the music's kind.

### Heard, not seen: the pictures misjudge tempo

At a tempo that is neither double nor half of rekordbox's, he had
given 15 tracks to ours on which Beat This has rekordbox's tempo: two
analysers of different make against ours. For those he got excerpts
to listen to, 15 s from the first part of the track and 15 s from the
last, once with a click on rekordbox's beats and once with a click on
ours (the clips are his music and stay on his machines). By ear he gave
13 of the 15 to rekordbox, found both fine on one and neither right on
one. So the pictures, the track laid over itself at each grid's beats,
are a good judge of where on a hit a grid sits and of which of two
beats half a beat apart has the kick, and a poor one of tempo: a grid
at a wrong tempo that sits on a hit every few beats still draws a
start at its line.

After that the CD rips stand at ours 50, both 1, rekordbox 33, neither
1, undecided 10 (with rekordbox or approved 195 of 368, rekordbox
itself 307) and the second playlist at ours 16, rekordbox 17,
undecided 3 (80 of 126, rekordbox itself 107). The other 27 tracks he
gave to ours or to both from the pictures at such a tempo are with
him to be heard; until then they count as he ticked them.

Judged by his decision where he made one (ours: the approved grid must
be kept; rekordbox: its grid within 10 ms and steady) and by rekordbox
elsewhere, the analyser of 373e328e is right on 1078 of the 1330
tuning-half tracks of the four sets that can be judged: 732 of 743 of
the collection, 71 of 107 of the first variety list, 80 of 123 of the
second playlist, 195 of 357 of the CD rips. That is the measure for
the next round. Two things were tried against it and not kept.
Following the tempo more readily (a straight grid has to explain 85 or
92 percent of the track and not 75) gains four CD tracks and loses 17
and 37 of the collection. And most of what is left is not tempo: on
139 tracks of the varied music the two grids have the same tempo and
beat and run apart over the track, and where our grid follows the
tempo there, both sit as tightly on the hits as each other on 61 of
85 tracks; where we kept one straight grid, rekordbox's is the tighter
one on 38 of 87 and ours on 7.

### The rest heard as well

He then heard the other 27. Of all 42 tracks at a tempo that is
neither double nor half of rekordbox's which he had given to ours or to
both from the pictures, the ear leaves 2 with ours, finds both fine on
9, gives 27 to rekordbox, neither on 2, and 2 he cannot tell. Where the
analyser has such a tempo and rekordbox another, rekordbox is right:
these are the analyser's errors, not rekordbox's. What stays with ours
at another tempo is nearly all double or half, where the question is
which tempo he wants.

| After both rounds | Ours | Both | rekordbox | Neither | Undecided | With rekordbox or approved | rekordbox itself |
|---|---|---|---|---|---|---|---|
| First variety list | 8 | 2 | 13 | 0 | 4 | 64 of 110 | 98 |
| Second playlist | 14 | 2 | 17 | 0 | 3 | 80 of 126 | 109 |
| CD rips | 34 | 7 | 41 | 2 | 11 | 185 of 368 | 321 |

By the score that judges a run by his decisions the analyser of
373e328e is right on 1061 of 1327 tuning-half tracks (collection 732
of 743, first variety list 64 of 106, second playlist 80 of 123, CD
rips 185 of 355), and the version before it on 1018: the tempo by
windows and the path are still a gain by the corrected decisions. The
figures of the section before this one were taken after the first 15.

### The tempo's choice, tried again: no other weighting does better

With the decisions as the truth for tempo (rekordbox's, or ours where
he gave the track to ours), the candidates the analyser weighs were
written out for every track of the four tuning halves and other rules
tried on them offline. On the 1139 tracks that could be matched the
true tempo is among the candidates on 1103, and the rule as committed
(the fold window by window, times a preference around 128 BPM an
octave wide) picks it on 1065. Nothing tried picks it more often:

- the preference counted for more or less (to the power 0 to 1.5),
  around 110, 120 or 140 BPM, 0.7 or 1.4 octaves wide: 806 to 1059;
- first the family by the fold alone (the first guess and its doubles,
  its thirds, its quarters), then the octave by the preference: 1020
  to 1064;
- the fold at each candidate's own half, third, double, threefold and
  fourfold period added to its score, or deciding the family: 922 to
  1066.

So the errors that are left at two thirds, three quarters, four thirds
and one and a half times the tempo are not a matter of weights: how
sharply the track folds at a period and at the levels around it does
not tell the beat from those relatives on these tracks. It needs
another kind of evidence. One is at hand: the raw tracker of the Mixxx
baseline. By the same truth our tempo is right on 1251 of 1327 tracks
and the raw tracker's on 1220, and they are wrong on different tracks:
of the 76 we have wrong it has 40 right, of the 107 it has wrong we
have 71 right. An arbiter between the two would have to be right on
two disagreements in three to gain anything; none is known yet.

### When to follow: the two grids compared, and what "drifting" is

Most of what the score still counts as wrong is not tempo: on 139
tracks of the varied music our grid has rekordbox's tempo and beat,
sits within 10 ms of it at the middle of the track, and the two run
apart along it; on 43 more it sits over 10 ms off.

Which grid sits on the hits there was measured (of a grid's beats with
a strong onset within 50 ms, the share whose onset lies within 12 ms of
that grid's usual place; on the tracks where the two grids agree it
comes out alike for both on 168 of 191). Where our grid follows the
tempo, the two are alike on 61 of 85 drifting tracks, ours the tighter
on 10 and rekordbox's on 14. Where we kept one straight grid,
rekordbox's is the tighter on 38 of 87 and ours on 7.

So a run that followed every track was made and rules that choose per
track between the committed grid and the followed one were tried on
the pair, by the score above:

| Rule | Right of 1327 | Collection, of 743 |
|---|---|---|
| Followed under three quarters explained (as it was) | 1061 | 732 |
| Every track followed | 937 | 616 |
| Followed wherever the followed grid is tighter by 0.12 | 1068 | 731 |
| The straight grid's tightness alone, under 0.80, to 85 percent explained | 1066 | 732 |
| To 85 percent explained, and the followed grid tighter by a tenth | 1068 | 732 |

The last is in the analyser since commit 0b7cd1b2. It is a small
change: seven tracks of the tuning halves, and on the held-back halves
(totals only) the count within 10 ms stays at 826, one CD track more
and one track of the collection fewer, while three in four of
rekordbox's beats are within 10 ms of ours on five tracks more. One
CD track whose grid he had approved by ear comes out followed now and
is his to hear again.

What the drifting tracks are came out of preparing excerpts for him to
hear: in the 15 seconds where the two grids are furthest apart they
are not a few tens of milliseconds apart but, on 16 of a sample of 20
tracks, 100 to 330 ms: for a stretch one of the two grids is on the
off-beat or between the beats, and comes back. Both sit on hits there,
which is why the tightness is alike. Whose grid slips is for his ear
(the sample is with him); if it is ours, a followed grid wants a check
of each stretch against the stretches around it.

### Whose grid leaves the beat, and three things that did not mend it

Beat This was asked as the third opinion on the 134 drifting tracks of
the three sets of varied music: in each 15 seconds where the two grids
are 60 ms or more apart on the middle beat, which grid has its beats
(over 70 percent of them within 40 ms of one of the grid's).

| On the drifting tracks | Our grid leaves the beat | rekordbox's does | Unclear | Never that far apart |
|---|---|---|---|---|
| Where our grid follows the tempo (86) | 48 | 7 | 23 | 8 |
| Where ours is one straight grid (48) | 9 | 16 | 14 | 9 |

So it is mostly our followed grid that leaves the beat for a stretch
and comes back, on about a fifth of a track's stretches, and where we
keep a straight grid it is more often rekordbox's Dynamic one that
does. It is not yet confirmed by his ear; a sample of 20 is with him.

What those stretches are, on the 86: 574 of them, four or five a
track, twelve beats long at the middle. In 278 our grid runs at a
tempo a few percent off rekordbox's there, which is a grid that has
let go and floats until it locks on again; in 255 it holds the tempo
with the phase a quarter, a third or half a beat off; in 41 it is at
four thirds or one and a half times the tempo for the stretch.

Three things were tried against it and none kept:

- putting sections back that lie between two steps of about half a
  beat, on the beat lists alone (130 sections on 58 tracks): 1066 for
  1068 by the decisions, and our grid still leaves the beat on 46;
- a stiffer path (its tightness 300 and 1000 for 100): 1067 and 1061,
  our grid leaving the beat on 43 and 45;
- more of the path's beats counted as unsure and spaced evenly (under
  half of what is strong, not a quarter): 1064, and 49.

The slips are not clean steps and not a matter of the path's
constants. What is left to try is in the following itself: a stretch
where the grid has little to go by keeps the tempo and the phase of
what is around it, and takes a new phase only from a stretch that is
sure of it.

### The import uses the analysis: phases 4, 5 and 6 begun

The track import (branch `track-import`, built on this one) analyses
every file it puts on a stick. So that it gets each improvement by
rebasing, the analysis has one home, here, and one call:
`domain::analyseAudio()` takes a track's samples and the tempo range
and gives the grid, its tempo as one number, the key and the waveform.

- **Phase 4, a first version.** `domain/waveform_from_audio` (now the
  library's `waveform.hpp`, see "The analysis as a library of its
  own"): three
  bands split at 150 Hz and 2 kHz, 150 entries a second, written for the
  import and moved here. The bytes of rekordbox's PWV7 and PWV6 are low,
  mid, high in that order; the public description of the format has
  mid, high, low. Measured on 8 tracks: byte 0 follows the level below
  150 Hz (0.87), byte 1 the middle (0.86), byte 2 above 2 kHz (0.88).
- **Phase 6, a first version.** `infrastructure/rekordbox/anlz_builder`:
  complete .DAT, .EXT and .2EX files from nothing, a tempo for every
  beat. The colours of PWV4 and PWV5 and the values of PWVC are guesses.
- **Phase 5, a first version.** `domain/key_from_audio` (now the
  library's `key.hpp`): the intake's
  prototype in C++, its learned weights as they are (chroma from the
  peaks of the spectrum in thirds of a semitone over five octaves, one
  weight an octave and note for major and for minor, fitted to
  rekordbox's keys on the tuning halves). The port gives the
  prototype's key on 2,550 of 2,551 tracks. Held-back halves, the same
  key as rekordbox: 848 of 1,245 (68.1 percent), where Mixxx's detector
  has 53.6 percent; by set 68.6 (collection), 67.2, 67.9 and 67.4. Of
  what it misses on the collection's held-back half, 52 are a fifth
  away, 57 the parallel key, 7 the relative, 110 something else.
- **The tempo range** is a setting (`music/analysisTempoRange`, four
  ranges, 70 to 180 when nothing is set), in Preferences under
  Analysis (with experimental features on). So are the preference for a whole BPM and
  only static grids (below), both off.

**Nothing is lost on the way to the stick.** The 751 tracks of the
collection's tuning half were imported into a folder standing in for a
stick with the import's command line tool: 703 imported (48 are the
same file as another), all with a grid, 28 of them followed, in 19
minutes. Read back, the rekordbox grid on the stick is a fresh
analysis's grid on every one of the 703: the same tempo, every beat
within 1 ms (the file holds whole milliseconds), the MP3s' place on
rekordbox's timeline included; and the Engine grid is the rekordbox
grid, every beat within 2 ms.

### When to follow, once more: nothing left in the rule

Every track run with its straight grid only (`st1`), so that a rule
which follows fewer tracks can be scored without the audio. By the
decisions: as committed 1068, never following 977 (collection 725 for
732), and the best rule found, not to follow where the straight grid
already sits tight on the hits, 1069 with the collection at 733 and one
approved grid lost. Not built.

Of the 7 collection tracks we follow and he gave to rekordbox, our own
straight grid is right on 2; the other 5 are wrong either way. What is
left on the collection are 11 single tracks, not a rule.

### rekordbox's straight grids to the microsecond: read 0.5 ms early, and put right

PQTZ holds a beat in whole milliseconds; the .EXT's PQT2 holds the rest,
in thousandths of one. For a grid of rekordbox's Normal analysis that
rest is real: with it the beats lie on one line to 0.05 ms (300 tracks;
with PQTZ alone to 0.53 ms), and it is 0.5 ms at the mean. For a grid of
its Dynamic analysis it is nothing: nearly every beat's rest is zero
(0.003 ms at the mean on the CD rips), those grids are on whole
milliseconds as rekordbox means them.

So the collection's reference was read half a millisecond early, the
three sets of varied music were read rightly. The benchmark now adds
PQT2 where a list names an analysis file. Against rekordbox's beats as
it means them, the committed analyser (run `h1`) had 547 of the 751
tuning tracks within 3 ms and not 591, its straight grids 1.9 ms early
at the middle and not 1.4.

Calibrated again by the rule as it was (the middle track about 1.5 ms
early, nine in ten early, no more late by over 3 ms than before): a
straight grid is given out 1.2 ms later than the place the onsets peak
at, where it was 0.7. A followed grid stays 3 ms earlier: that was
measured against Dynamic grids. Run `h3`:

| Collection, straight grids against rekordbox's real beats | Before | After |
|---|---|---|
| Tuning half, within 3 ms (of 751) | 547 | 590 |
| Tuning half, 3 to 10 ms | 112 | 69 |
| The middle track | 1.9 ms early | 1.4 ms early |
| Later than rekordbox, of those near it | 5 percent | 10 percent |
| Held-back half, within 3 ms (of 724) | not run | 566 |

By the decisions the collection stays at 732 of 743. The varied music
loses three tracks at the 10 ms line (1065 for 1068 over all four sets;
held back, within 3 ms: second playlist 31 for 31, CD rips 103 for
107): our straight grids there are measured against Dynamic grids,
which sit earlier than rekordbox's own straight ones, and are now half
a millisecond further from them.

Two things that follow and are not done here. The scoring by decisions
compared a half-beat grid's offset as a number, where minus and plus
half a beat are the same grid; it now compares around the beat. And the
app's own reader of rekordbox grids (`readTrackAnalysis`) still takes
PQTZ alone, so a grid copied from rekordbox to Engine arrives half a
millisecond early at the mean; changing it changes what the Beat Grids
page calls "already the same" for every grid copied so far, which is
for Sebastian to decide.

### A new playlist through the import, and: in doubt the double

A playlist of 280 MP3s of indie and electro, 18 hours, music the
analyser never saw, imported onto a stick by the test build and analysed
by rekordbox 7 in its Dynamic mode. What the import wrote is what the
analyser gives: the grid on the stick is a fresh analysis's on all 280,
every beat within 1 ms, and so is the key.

| The stick's grid against rekordbox's | Tracks | |
|---|---|---|
| Within 3 ms, start to end | 94 | 33.6 percent |
| 3 to 10 ms, start to end | 89 | 31.8 percent |
| The same beat, over 10 ms apart in places | 60 | 21.4 percent |
| The same beat, over 10 ms off throughout | 2 | |
| Half a beat out | 11 | 3.9 percent |
| Another tempo | 24 | 8.6 percent |

The key is rekordbox's on 189 (67.5 percent; 68.1 on the held-back
halves before). Our straight grids sit 3.2 ms after rekordbox's Dynamic
grid at the middle (later on 138 of 149), the followed ones 0.9 ms
before it.

**Heard (59 tracks, 2026-11-25).** Of the 24 at another tempo: rekordbox
21, ours 1, neither 2. Eighteen of the 24 are at half of rekordbox's
tempo (rekordbox 150 to 182 BPM, ours 75 to 91), and of those rekordbox
is right on 17. Half a beat out, 11: ours 6, both 1, rekordbox 2,
neither 1, not sure 1. Over 10 ms off, 2: rekordbox 1, neither 1. The
ten straight grids latest against rekordbox's (6 to 10 ms): both fine 6,
rekordbox 2, ours 1, not sure 1. Twelve of the sixty that run apart:
both fine 5, not sure 5, one each. So by ear we are wrong on 28 of the
280 and rekordbox on 11, and what runs apart is mostly two grids that
are both fine.

**The tempo range does part of it.** Analysed in 88 to 175, the playlist
has rekordbox's tempo on 268 tracks for 256: 14 of his 21 come right and
4 others are lost.

**A tempo or its double, counted.** On the tuning halves (the four sets
and this playlist's), where both lie in the range: where we take the
slow one it is the wrong one on 22 tracks of 68, where we take the fast
one on 3 of 247. The mistake has one side.

**What does not tell them apart.** What sits on the beats and between
them in three bands (a snare between the kicks, how alike consecutive
beats are): truly slow tracks alternate more from beat to beat (1.37 at
the middle for 1.09) and have less between the beats (0.68 for 0.87),
but fitted with one track left out at a time it moves as many tracks
wrongly as rightly (7 and 8), with the folds' ratio added too.

**In doubt the double** (his word, 2026-11-25: more beat lines help the
DJ). Where the double of the chosen tempo lies in the range and the
track folds there at least three quarters as sharply, it is the tempo.
Three quarters is where it stops paying: scored from a lab run that
printed every tempo tried, 30 tracks gained and 6 lost at 0.75, 42 and
15 at 0.65, 45 and 23 with no limit. Run `d2`, tempo right, with
rekordbox's tempo as the right one and his ear on this playlist:

| | Before | After | Gained | Lost |
|---|---|---|---|---|
| Tuning halves (1,108 tracks) | 1,032 | 1,052 | 26 | 6 |
| Held-back halves (1,057) | 1,000 | 1,010 | 14 | 4 |

On the playlist itself, all 280: another tempo 24 to 9, within 10 ms
start to end 183 to 195, wrong by ear 28 to 17.

**It goes against what he heard on 2026-11-24.** With those answers
counted the tuning halves stand at 1,052 for 1,056 (14 gained, 18 lost),
and the scoring by decisions at 1,045 of 1,327 for 1,065: on the CD rips
he gave 15 of the tracks now doubled to our slower tempo against
rekordbox's double (second playlist 4, first variety list 2, collection
1). He trusts the later round more and chose the double; the rule
follows that. If the earlier answers are to stand, the rule is too
strong and nothing found so far tells the two kinds of track apart.

Left on the playlist's tempo: four tracks still at half (their double
folds under three quarters as sharply), and five at four thirds, two
thirds or further off.

### What an analysis costs

Measured in an optimised build, one track at a time, a track of four
minutes at the middle: decoding 0.3 s, the grid 1.47 s, the key 0.68 s,
the waveform about 0.1 s. (The build the suite runs in is a Debug one
with this file alone optimised: its times for the grid are real, its
times for the key and for decoding three times too long.)

Over half of the grid's time was its band filters, each pass over the
whole track for one filter, and a tenth the smoothing of the folds,
which worked out where every step lies by two divisions. With every
sample through all the filters of a band in one pass each way, and the
smoothing without the divisions away from the ends, the grid takes
0.77 s, and on the 280 tracks of the indie playlist every beat is the
same as before.

What is left, largest first: the band filters still (0.35 s; the bands
could run beside each other, or the low bands at a lower rate, which
changes the numbers a little), the key's transforms (0.45 s; half of it
would go with a transform made for real input, with the same proviso),
reading the decoded audio, the grid's own transforms.

### The analysis as a library of its own

The code that listens to the music (grid, key, waveform, and the one
call that runs them) is in `lib/musicanalyze` now: a directory with its
own build file, C++20 and the standard library, nothing from the rest
of this tree. So that another program can use it, Mixxx say, by carrying
the directory; its README says how. Seabass reaches it as before:
`domain::analyseAudio()` and the `domain/` headers are still there and
are the library's types and calls under the names Seabass had for them
(a beat, `domain::Beat`, is the library's beat). `SeabassGridAnalyser`,
the analyser behind the port the benchmark runs every analyser through,
reads a source to its end and hands the samples over.

It was a move and nothing else: every track of the five sets analysed
before and after, 2,831 of them (one file of the CD rips cannot be
decoded), and every beat, every key and every other number the
benchmark writes is the same.

What came with it:

- **A version** (`version.hpp`, 0.1.0 then, 0.2.0 with the audio in
  pieces) for the interface.
- **A revision for each part** (grid, key, waveform, each at 1 then;
  the grid at 2 since the audio in pieces): a
  number that goes up with every change after which the same audio can
  give another result, and with no other. `Analysis::revisions` carries
  them with a result, for the import to keep beside what it writes, so
  that it is known later which code analysed a track and which tracks
  an improved analyser would do differently. (A grid a DJ has corrected
  by hand is not to be analysed again on those grounds: the import's
  ledger keeps a fingerprint of the grid it wrote for that.)
- **A check that a revision is not forgotten.** The library's own test
  (`musicanalyze_test`, which needs nothing but the library) generates
  audio, and `tests/results.txt` holds what each part makes of it under
  the revision it was written with: every beat of five grids, their
  tempo, two keys and their margins, the levels of two waveforms. A
  result that has changed under a revision that has not fails, and the
  file cannot be written again until the number is raised. Four builds
  (GCC with and without optimisation, Clang, Clang with fused
  multiply-add as on ARM) write the same digits, every beat on the same
  thousandth of a millisecond, so the room a number has is small: 0.005
  ms a beat. Checked red: straight grids given out 0.01 ms later with
  the revision left alone (fails, and the write is refused), the
  revision raised with the file left alone (fails), one beat of a
  followed grid moved by 0.05 ms (fails), the waveform's upper edge at
  2010 Hz for 2000 (fails). It is a reminder and not a proof: it sees a
  change on the audio the test makes, and music has more in it.

Not moved yet: the large tests of the analysers
(`tests/seabass_grid_analyser_test.cpp`, `key_from_audio_test.cpp`,
`waveform_from_audio_test.cpp`) stay in Seabass's suite, because they
use the generator of synthetic tracks in `tools/synth_track`; they run
against the library as they did against the code where it was.

### Audio in pieces

An analysis held the whole track: its samples, a copy of them as
doubles, a copy of that for the band in hand. That is what limited the
import to mixes of an hour and a half. Now the library takes the audio
as a decoder gives it (`Analyzer`, and `BeatGridAnalyzer`, `KeyAnalyzer`
and `WaveformMeter` for the parts: `feed()` pieces of any length, then
`finish()`), and the calls that take a whole track are those, fed once.
`domain::analyseAudio()` takes a source as well as samples.

- **The key and the waveform** went from front to back already: the
  same sums in the same order, a frame or an entry at a time.
- **The grid** reads the audio in its first stage only (the bands, their
  envelopes, the rises: one value a millisecond), and everything after
  works on that. Its filters run both ways, and backwards from the end
  of a track wants the whole track. They run backwards over blocks of 8
  s now, each from 1 s past its end: what lies further on is left out,
  and of the slowest filter (the high-pass at 30 Hz) a second leaves 4
  parts in 10^32. The power of the low bands was transformed in pieces
  already, and the last values of a band are read against its end, so
  those wait for the end.

Pieces and whole are one sum: the blocks lie at the same samples however
the audio is cut, and on the generated tracks of the library's test a
grid, a key and an analysis fed in uneven pieces are those of the whole
to the last digit.

Against the filters run over the whole track, as they were: every key
and every waveform the same on all 2,831 tracks, and every beat the
same on 2,828. On three, all CD rips with a quiet beginning and a
followed grid, beats of the first seconds moved: 54 beats by two
thousandths of a millisecond on one, 18 beats by up to 8 ms on another,
one beat by 20 ms on the third. It is not the look-ahead (the same at 1,
4 and 8 s; with one block for the whole track every value is the same
to the bit), it is rounding: filters this far below the sample rate
multiply up the rounding of each sample's last digit, to a part in
10^10 of the onset function, and a backward run begun elsewhere rounds
otherwise. Where a followed grid's choice between two onsets is that
close, it can fall the other way. (Another compiler's or another
processor's arithmetic will do the same to such places; a choice that
close is one to make less close, later.) So the grid's revision goes to
2. The library's results file, written by the filters over the whole
track, has every one of its beats within 0.005 ms as before, and a
block filter broken on purpose fails it three ways: no look-ahead, 20 ms
of look-ahead, a sample lost at each block's end.

No grid is looked for under 8 kHz any more (the key and the waveform
stop there too): under 3 kHz the filters of the highest band are no
filters at all, and what came out was noise. No file a DJ plays is
sampled that low.

What it costs, measured (optimised build, a process that does nothing
else, 44.1 kHz): the grid of a four minute track 0.79 s for 0.78 s; and
at the peak about 45 MB whatever the length and 3.5 MB for every minute
of music: 56 MB for four minutes, 245 MB for an hour, 357 MB for an
hour and a half, 445 MB for two hours. At 96 kHz, 287 MB for an hour.
A whole hour handed over in one piece is 850 MB, most of it the samples
(it was about 1.9 GB by the code before, not measured then). The rises
of each band, a value a millisecond, are kept in pieces of a minute: a
vector left to grow by doubling held up to twice the track. One thing
found on the way: with the filters' memory kept in the object instead
of in the loop's own variables the grid took a quarter longer, since
every sample written had to be taken for a change to it.

Left for later: the bands could now run beside each other on several
cores (it was memory that spoke against it); and the import still
decodes a file whole before it analyses, which is its side of this.

### Where the tempo stands, and Engine DJ on the indie playlist

Every track of the five sets, 2,832, our tempo against rekordbox's,
before "in doubt the double" and now:

| | Before | Now |
|---|---|---|
| The same tempo | 2,552 | 2,598 |
| Half of rekordbox's | 112 | 41 |
| Double rekordbox's | 19 | 41 |
| Another (thirds, quarters, no relation) | 148 | 151 |

Half of rekordbox's by set: collection 4 to 1, first variety list 11 to
6, second playlist 29 to 13, CD rips 50 to 17, indie playlist 18 to 4.
The doubles are the rule's price and nearly all on the CD rips (12 to
31). Every answer on a half or a double tempo of those sets was given
from the pictures on 24 November (the two listening rounds of that
night were tempos that are neither), and pictures misjudge tempo: a
listening page with all 67 of them is out.

Engine DJ analysed the same 280 files of the indie playlist (its
library on the Mac, a copy of it read). Against rekordbox's grid, by
the dashboard's classes:

| | Engine DJ | Ours, as imported | Ours, now |
|---|---|---|---|
| The same tempo | 251 | 256 | 271 |
| Half of rekordbox's | 24 | 18 | 4 |
| Within 10 ms, steady | 112 | 183 | 195 |
| Within 10 ms, drifts over 10 ms | 87 | 60 | 61 |
| On the beat, over 10 ms off | 38 | 2 | 3 |
| Half a beat out | 14 | 11 | 12 |

Engine's grids are straight on every track (ours follows the tempo on
73), which is why they run apart from rekordbox's more often, and sit
3.6 ms after rekordbox's at the middle track. Its 24 half tempos are
all tracks rekordbox has at 158 to 182 BPM; of the 16 of them heard,
15 went to rekordbox. By the ear, on the 59 tracks heard and taking the
rest as right where a grid is with rekordbox's: rekordbox wrong on 11,
ours on 17 (28 as imported), Engine on 25 at the least, with 48 more on
which it is away from the grid rekordbox and ours share and which
nobody has listened to.

### Right and wrong, with listening as the ground truth

The count from here on: a track that was listened to is right or wrong
as the ear said, for each of the two grids heard (rekordbox's, and ours
as it was), however close the two are; where the ear found neither
right or could not tell, the track counts against nobody. A track
nobody listened to is
right for rekordbox, and right for another grid when that is in line
with rekordbox's: the same tempo, the same beat, within 10 ms at the
middle (running apart in places still counts: by the ear those are
mostly fine either way or cannot be told). A grid nobody heard on a
track that was listened to (ours after a change, Engine DJ's) takes the
verdict of the heard grid it is in line with, and is not counted right
where it is in line with neither. Answers given from the pictures are
not listening. Outside the tracks heard, the count leans on rekordbox.

Every track of the five sets, 2,826 (the damaged file and the wrong
recordings out), of which 101 were listened to:

| Set | Tracks | Heard | rekordbox right | Ours right, before the double rule | Ours right, now |
|---|---|---|---|---|---|
| Collection | 1,475 | 0 | 1,475 | 1,310 | 1,311 |
| First variety list | 110 | 8 | 108 | 81 | 85 |
| Second playlist | 231 | 4 | 231 | 159 | 171 |
| CD rips | 730 | 30 | 726 | 497 | 508 |
| Indie playlist | 280 | 59 | 260 | 242 | 253 |
| All | 2,826 | 101 | 2,800 (99.1 %) | 2,289 (81.0 %) | 2,328 (82.4 %) |

On the indie playlist rekordbox is wrong on 9, ours as imported on 27,
ours now on 14, Engine DJ on 60; on 11 the ear could not tell or found
neither right. Over all five sets rekordbox is wrong on 11 and ours on
480 (522 before the double rule), with 15 tracks undecided. (The count
given first, 11, 28 and 17 on the indie playlist, let a grid within 10
ms of the right one pass where the ear had preferred the other, and
counted "neither" against both.)

What is not in line with rekordbox now, and so not right unless heard
so: on the collection 82 tracks over 10 ms off, 73 half a beat out, 9
at another tempo; on the CD rips 154 at another tempo, 55 over 10 ms
off, 21 half a beat out. The collection's were looked at on the
pictures for its tuning half, which show where a grid sits though not
its tempo: 85 answers, 69 of them for ours. With those answers counted
as well (and none from the pictures on tempo), rekordbox is right on
2,710 (95.9 %) and ours on 2,398 (84.9 %); on the collection 1,399 and
1,368.

**Counted against his ear and rekordbox, 1 December.** The analyser as
on master (GridRevision 6), the same 2,826 tracks, by then 233 of them
heard on listening pages that play a click on every beat of the grid. A
track he heard counts as his ear said, and an answer counts only for the
exact grid he heard. On the 2,593 tracks nobody heard, rekordbox is right
by definition and ours is right where it is in line with rekordbox's
grid: about 92 % of the count follows rekordbox's grid, not an ear. The
answers he gave from the pictures (about 85) are not in this count. Ours
is right on 2,412 (85.4 %), wrong on 354, undecided on 42, and not heard
on 18: tracks where ours differs from a rekordbox grid he heard, and ours
itself was never heard. rekordbox is right on 2,731 (96.6 %), wrong on
60, undecided on 35.

### How sure the analyser is of itself, and the key against keys given by people

The analysis says how sure it is: the grid a confidence from 0 to 1 (how
much of the track the grid explains) and whether it follows a moving
tempo, the key a margin (how far the best key's score is ahead of the
second best's). The waveform says nothing of the kind: it is a
measurement. The use Sebastian has in mind (26 November) is a list of
tracks that had better be analysed again, by a later Seabass or by
another program. Where the numbers are kept: in Seabass's own record on
the stick, for now. Looked at and not taken: a section of our own in
rekordbox's `.EXT` analysis file (the format is a chain of tagged
sections, and rekordbox's own files differ in which they hold: of 2,851
real ones 1,073 have `PVB2` and 24 lack `PSSI`; no player has been tried
with one it cannot know), Engine's database (no spare field, and
libdjinterop refuses a table or column it does not expect), and the tags
of the music file itself (the only place that survives an import into
another program, and a change to the user's music, which Seabass never
makes).

**What the grid's confidence is worth**, on the 2,808 tracks of the five
sets judged right or wrong by the count above (480 wrong, 17 %). Of the
269 tracks with a confidence under 0.3, 124 are wrong (46 %); between
0.95 and 1, 153 of 1,562 (10 %). The least sure tenth of the tracks
holds 26 % of the wrong grids, the least sure half 71 %. It sees a grid
at another tempo sometimes (214 wrong grids, middle confidence 0.66, a
quarter of them at 0), a grid over 10 ms off hardly (155, 0.89), and a
grid half a beat out not at all (107, 0.95, where the right grids have
0.97): a grid on the off-beats explains the track as well as one on the
beats. So it marks the worst cases and is no ranking. A better number
would say how close the choice between a tempo and its double was, and
between the beat and the off-beat. Followed grids are wrong more often
than straight ones (168 of 613, 27 %, against 312 of 2,195, 14 %).
(`analysis_benchmark` writes the confidence and the margin beside each
result.)

**The key against keys given by people.** The GiantSteps key set (604
two-minute clips of electronic music) and the GiantSteps-MTG set (1,159
clips whose key the annotators were sure of) have keys given by people,
not by a program; rekordbox 7 and Engine DJ analysed the same clips.
Right, rekordbox / Engine DJ / the weights the key detector was ported
with: 58.8 / 59.4 / 61.4 % on the first set, 57.6 / 54.4 / 57.5 % on the
second. The two programs agree with each other on 67 and 53 % of the
clips. So neither is a truth, ours is at their level, and a key "as
rekordbox has it" (the 68 % above) measures what a DJ is used to, not
what is right. The weights are fitted to rekordbox's keys; fitting them
to the keys given by people has not been tried. Flattening each frame's
spectrum first, the one change that had gained against rekordbox, gains
2.5 points on one set and loses 1 on the other: not taken.

That was Key 1. Key 2 (library 0.7.0) reads the picture from the
harmonic part of the audio (the drums taken out by median filters over
a short transform below 2.4 kHz) and the tuning to a fifteenth of a
semitone, with the same weights. Each set was halved once, the changes
chosen on one half and scored once on the other: exact on 65.2 percent
of the held-back GiantSteps clips (302) and 64.7 of the held-back MTG
clips (575), where Key 1 has 63.9 and 57.2, rekordbox 7 60.6 and 59.0,
Engine DJ 60.3 and 53.4. It takes about twice as long. Three generated
minor tracks (chords i VI III VII, which are also the relative major's
vi IV I V) now read as their relative major, where Key 1 had the minor
by a hair.

Key 1's margin, against the same 1,763 keys (Key 1 wrong on 41 %, Key 2
on 36 %): wrong on 65 % of the least sure fifth of the clips and on
16 % of the surest fifth; the least sure half holds 70 % of the wrong
keys. Key 2's margin has not been scored this way. Worth a list,
and no more exact than that. (Clips of two minutes at a low bit rate,
and electronic music only.)

### The tempo's choice with the ear as the truth, and why a followed grid slips

With the answers from the pictures gone as a truth on tempo, the rules
for choosing among a tempo's relatives were scored again (27 November;
tuning halves, the ear where he listened, rekordbox elsewhere). A tempo
or its double: of 308 pairs on straight grids the faster one is the
true one on 275, and by the slower tempo of the pair on 97 to 99 in a
hundred under 76 BPM, 93 at 76 to 80, 81 at 80 to 84, 63 at 84 to 88
and 35 at 88 to 92. A margin for "in doubt the double" that grows with
the tempo is right on 1,022 tracks where the flat 0.75 is right on
1,017 of 1,058, and loses five when it is fitted on four sets and
judged on the fifth. A choice fitted over every candidate (how sharply
the track folds there and at its levels, the tempo, the family) is
right on 1,048 where the rule as it is has 1,043 of 1,149, with the
true tempo among the candidates on 1,102. Nothing to change.

What is left on varied music is mostly the followed grid. On the three
varied tuning sets 279 of 604 grids are within 10 ms of rekordbox's; of
the CD rips' 183 followed ones 62 are, 63 run apart from it and 45 end
at another tempo. Per window of the tempo curve (8 s, 218 followed
tracks, 29,045 windows): the curve finds a rhythm in 41 in a hundred of
them and has rekordbox's tempo there on 96; in the other 59 it has no
period of its own and takes the one between its neighbours, which is
over 1.5 percent off rekordbox's tempo on 37 in a hundred of those
windows, and there Beat This has rekordbox's tempo on 4,471 and the
curve's on 436. Four in five of the windows where our grid is apart
from rekordbox's are windows without a rhythm of their own. Tried on
that, each a whole run: a window's own period from a looser test (275
and 276 within 10 ms for 279), the path's onsets lent by the beats
around them (280, 278), the mean taken off them (280), the curve's
windows read together with their neighbours (274, 277, 271; with the
looser test 281). The last takes a third and more off the windows with
a wrong tempo and a sixth off the windows apart, and moves no count: a
track with
one slip left is still a track that runs apart. Why the onset function
has no rhythm in a window where two other analysers find the tempo is
the section after next.

### A second library of electronic music, his ear on it, and the grid set on its clicks

A stick of club and house music, analysed by its owner's rekordbox (its
Normal analysis: one straight grid a track), read from a backup of the
stick and never from the stick: 1,089 tracks with a grid and their
audio, a tuning half of 535 and a half kept aside of 554. The analyser
as it was, tuning half: within 3 ms of rekordbox's 388, 3 to 10 ms 71,
running apart 11, over 10 ms off 42, half a beat out 20, another tempo
3. Our straight grids are 0.7 ms before this rekordbox's at the middle
track, where they are 1.4 ms before the collection's.

The two classes of difference were looked at before anything was
changed, and both turned out to be rekordbox's for the most part. Half
a beat out: on the 20 tracks the bands a kick lives in (150 Hz to
2 kHz) have their attack on our beat on 16 and 12 and on rekordbox's on
1 and none, as they have it on the beat of 56 and 57 of 60 tracks on
which the two grids agree; heard with a click on each grid (28
November), ours is on the beat on 13, rekordbox's on 1, and 6 cannot be
told. Over 10 ms off: the tempo is the same to the thousandth and ours
is the earlier one on nine in ten. On 23 of them, 11 to 35 ms early,
the whole attack of the kick lies at our line, its click included, and
rekordbox's line is where the kick's body comes up (the audio from 70
to 150 Hz): long kicks. Seen on a picture of four beats and heard with
a click on each grid: by the ear ours on 22 and both on one, by the eye
ours on 20, rekordbox's on 2, one not to be told. The beat of a kick is
its attack, then, which is what erring early was for: a grid on the
body cuts a loop into the kick. On the tracks where the two grids
agree, rekordbox is on the click whatever the body does (its line
0.9 ms after the click and 0.06 ms more for each millisecond the body
trails it, 148 tracks): the body is where its grid ends up on some long
kicks, and no habit of it.

By the count of the section on listening, this tuning half: rekordbox
right on 494 and wrong on 35, ours right on 506 and wrong on 23, six
not decided; only tracks on which the grids differ were heard, and
every other one counts for rekordbox. Of the 22 against ours (19 over
10 ms off that nobody heard, 3 at another tempo), 11 are a grid of
rekordbox's at a tempo a hair off (the click keeps its place against
our beats through the track and wanders against its), 2 more are long
kicks, and three are faults of ours: a followed grid that wanders, a
grid 18 ms late on which ours is the one on the body, and one whose
first third is 91 ms off.

The click itself turned out to be what rekordbox's straight grids keep
to. Around every beat of a straight grid of ours, the moment the audio
from 2 to 8 kHz rises fastest, and of those the middle over the half of
the beats on which that band is strongest: on the tuning halves of the
collection and of the stick it lies at rekordbox's beat and 0.6 ms
after it at the middle track, and half of the tracks are within a
quarter and a third of a millisecond of that. The same of the audio
under 180 Hz lies 30 to 60 ms after the beat and goes with nothing, and
of all the audio together 4 and 6 ms after it with half of the tracks
spread over 9 ms. The onsets,
which place a grid by the weight of the hit, are 1.4 and 0.8 ms before
rekordbox's with half of the tracks spread over 1.4 and 1.9 ms.

So a straight grid is set on its clicks (`HitBeforeTheClickMs`, grid
revision 3): where the beats agree on the click to within 5 ms (the
middle half of them), 0.7 ms before it, by 5 ms at most. Straight
grids within 10 ms of rekordbox's, before and after:

| | within 1 ms | half of them within | later than rekordbox's |
|---|---|---|---|
| collection, tuning half (655) | 213, then 466 | 1.4 ms, then 0.6 | 10 in a hundred, then 3 |
| stick, tuning half (450) | 212, then 321 | 1.9 ms, then 0.9 | 30, then 26 |
| collection, half kept aside (620) | 215, then 444 | 1.4 ms, then 0.6 | 10, then 5 |
| stick, half kept aside (481) | 235, then 341 | 1.6 ms, then 0.9 | 25, then 24 |

Within 3 ms, of all the grids of a half: collection 591 to 620 of 751
and 566 to 574 of 724, stick 388 to 403 of 535 and 426 to 431 of 554:
most were inside 3 ms before, and the gain is smaller on the halves
kept aside than on the ones the rule was chosen on. No grid changes its
class otherwise (two of the stick's that were over 10 ms off no longer
are, and none leaves 10 ms), none its shape, no key changes.

On varied music the sets hold rekordbox's Dynamic grids, which sit some
3.6 ms before its Normal ones: a straight grid of ours is 1.5 to 3.2 ms
later than those at the middle track as it is, and set on its clicks
0.1 to 0.5 ms more. Of the varied tuning halves' grids 238 are then
within 3 ms where 250 were, of 734, and one more runs apart; of the
halves kept aside 184 where 192 were, of 617, and one more is over
10 ms off. Against rekordbox's Normal
analysis of the first variety list, which is the like-for-like
measure and the only one there is, nothing moves: 15 of 59 straight
grids within 3 ms before and after.

Beside the rule, on the tuning halves: 0 ms for 0.7 puts ten more of
the collection's grids within 3 ms and four in ten of them after
rekordbox's; going all the way to clicks further than 5 ms puts more
grids over 10 ms off than it brings within 3 ms, and not going at all
leaves a few outside that 5 ms bring in; a grid moved only later (and
never earlier) has eight more within 3 ms and one in five after
rekordbox's instead of one in eight. Reading the click as its one
steepest step, or leaving the band open above 8 kHz, gives the same
counts to a track or two; the band has its top so that a file's sample
rate does not change it. An analysis holds a megabyte more for each
minute of music (the band's size in quarters of a millisecond, in one
block: kept in pieces among the bands' rises it held on to what they
free, and the same megabyte cost two and a half).

Open on this library: a grid that is late against clicks its beats
agree on could go all the way back to them (seven tracks of the two
tuning halves; his ear first), and the three faults named above.
### Why the tempo curve found no rhythm in played music, and that it hears 10 ms wide now

On varied music most of what is wrong with a followed grid goes back to
the tempo curve (28 November). Of the 8 s windows of the 218 followed
tracks of the three varied tuning sets it found a rhythm in 41 in a
hundred, and had rekordbox's tempo there on 95; in the others it carried
the period through from its neighbours, which is over 1.5 percent off
rekordbox's tempo there on almost four in ten, and on those Beat This has
rekordbox's tempo ten times for once that it has the curve's. Four in
five of the windows in which a followed grid is apart from rekordbox's
are windows without a rhythm of their own.

The cause is how wide a hit is. A rise of the onset function is a few
milliseconds wide, and 8 s repeat at a lag only as far as their hits
come back to within that width. A drum machine's do. A band's do not:
the gaps between rekordbox's own beats differ by 8 ms in the windows
that repeat as they are and by 11 ms in those that do not (the middle of
their spread). With every rise spread by a Gaussian of 10 ms before the
curve reads the function, and only the curve (where in the beat a hit
is, is read from the function as it is), a window on its own has
rekordbox's tempo on 96 in a hundred of the first kind, for 94, and on
71 of the second, for 59; six in ten of the second kind then pass the
curve's test for a period of their own, and are right on 83 in a
hundred. 5 ms gains two thirds of that, 20 ms no more, 40 ms loses the
tempo,
and a width that grows with the beat is no better than one in
milliseconds.

What it is not, each measured on the same windows: the bands (the
analyser's own high bands read as sharply are right less often than its
five together, 44 to 51 in a hundred for 59; a spectral flux of 24
bands is right on 64, and its frames are 23 ms long: it hears wide by
its making), the length of the window (16 s as it is: 63), a
tempo that moves inside the window (a slope fitted inside finds
nothing, and 4 s windows cost more than they find). What is left is one
weak window in eight that no variant gets right: there Beat This has
rekordbox's period on four in ten, and rekordbox's period is no peak of
the function at all on eight in ten. Not one reference there, and not
in this way of listening.

By tracks, within 10 ms of rekordbox's, before and after:

| | tuning half | half kept aside |
|---|---|---|
| CD rips | 153, then 172 of 368 | 154, then 177 of 362 |
| second playlist | 67, then 68 of 126 | 50, then 51 of 105 |
| first variety list (all tuning) | 59, then 57 of 110 | |
| indie playlist | 86, then 86 of 130 | 109, then 109 of 150 |
| collection | 660, then 659 of 751 | 626, then 626 of 724 |
| club stick | 459, then 458 of 535 | 485, then 485 of 554 |

On the CD rips another tempo than rekordbox's goes from 79 tracks to 74
and from 75 to 59, and over 10 ms off from 32 to 18 and from 23 to 13:
tracks in most of which no rhythm was found, which had a straight grid
for that and are followed now (183 of the tuning half were followed,
230 are). A straight grid that stays straight does not change.

Beside it in the lab, tuning sets (939 of 1,355 within 10 ms before):
10 ms 956; 20 ms 958, with more grids running apart; 10 ms and a lag
scored with four of its multiples 955, and one track left without
beats; 10 ms for the following alone, the decision whether to follow
left to the function as it is, 950; for the beat path alone 942. (What
was tried before the cause was known is in the section before last.)

By Sebastian's decisions on the tuning halves the gain is smaller,
1,039 right of 1,317 for 1,033: a grid he approved that comes out
otherwise counts as lost until he has seen it. Nine tracks on which he
had preferred our grid to rekordbox's do (three of the collection, two
of the first variety list, four of the CD rips); both versions of each
are with him to look at and listen to.

### What he heard on those nine, and that the curve measures sharply where it hears sharply

He listened on 28 November. By ear the new grid follows the playing
better on two of the nine and the old one on one; on six he could not
tell (by the pictures: one, one and seven; on one track eye and ear
disagree, and the ear decides). The six count as undecided from here
on, as every "cannot tell" does: they had counted as right while the
grid he approved stood.

The one he heard as worse is a track of machine drums with a passage
of 76 s without them. Its grid ran early by 15 ms every half minute
through its third minute, 88 ms in the end, and then jumped back. In
the windows with drums the wide curve's periods scatter, six windows
in a row from 447.61 to 447.92 ms a beat, where the same windows of
the onsets as they are give 447.75 to 447.80. Through the passage
neither curve has a rhythm, and the grid is carried at what lies
between the readings at the passage's edges: 447.92 falling to 447.60
as heard wide, 447.75 rising to 448.38 read sharply. Carried at the
first it comes out over an eighth of a beat beside the drums. There
the follower does not take the beat for its own; after three windows
it takes what is heaviest in them, which on this track is something
else, and spaces the passage's beats evenly towards that.

So the curve hears wide and measures sharply. A window that has a
rhythm in both curves, the two a percent apart at most, takes its
period from the onsets as they are; the windows with no rhythm lie
between those. The wide curve still says where there is a rhythm at
all, and gives the period where only it hears one.

| | tuning half | half kept aside |
|---|---|---|
| CD rips | 171, then 169 of 368 | 177, then 177 of 362 |
| second playlist | 68, then 68 of 126 | 50, then 49 of 105 |
| first variety list (all tuning) | 57, then 57 of 110 | |
| indie playlist | 86, then 87 of 130 | 109, then 109 of 150 |
| collection | 659, then 659 of 751 | 626, then 627 of 724 |
| club stick | 459, then 459 of 535 | 485, then 486 of 554 |

(Within 10 ms of rekordbox's, before and after: 1,500 and 1,499 of
2,020, 1,447 and 1,448 of 1,895.) No gain in these counts and none
meant. Of the 3,920 tracks 492 have another grid, 7 of them by over
3 ms at their middle beat; most differ in one stretch. The track above
has the grid he approved again, to two hundredths of a millisecond, and
the two he heard as better with the wide curve keep the grid they have
today. Four more grids he had approved change by over 3 ms at some
stretch (three of the collection, one of the CD rips); they and the
track above are with him to look at and listen to before this goes
anywhere.

Beside it in the lab, tuning halves. Without the limit of a percent:
92 tracks come out otherwise, as near to rekordbox's beats as with it
(49 in a hundred of the beats within 10 ms either way), 1,500 within
10 ms; on the halves kept aside 1,444 for 1,448. The limit stays for
that and because it leaves fifty grids as they are; no generated audio
reaches it (it takes two lines of hits whose strengths lie within a
narrow band of each other), so the library's test does not either. A
finer reading of the wide peak itself, a parabola through the eight
lags either side of its top: 1,481 within 10 ms for 1,475 (of the
1,964 tracks of the lab's runs, which had half of the first variety
list), nearly all of it on the CD rips; it does not cure the track above and
moves the two grids he heard as right, and is kept as an idea for the
windows only the wide curve hears.

The library's test has such a track made of sounds: machine drums
with a looser line of hits beside them, 3 ms a beat slower and up to
10 ms off its own time, two minutes without drums, and the drums again.
Read 10 ms wide the two lines are one peak; the grid slides along the
kicks (66 of 209 have a beat within 25 ms on the first of three such
tracks) and is anywhere in the passage. With this, nine in ten kicks
and every beat of the passage have one. Six ways of breaking it make
the library's test fail; removing the limit of a percent is the
seventh, and is not caught.

The second reading is made only for a grid that is followed, and costs
6 to 7 in a hundred of the grid's time there (six followed tracks one
at a time: 3.87 s, then 4.12 s); a straight grid takes as long as
before (seven tracks: 5.87 s, then 5.82 s).

### Tracks by their tempo map, and two that get one straight grid

The library's test makes tracks from a tempo map now (so many seconds
from one tempo to another, a kick on every beat, a clap on the second
and fourth, a hat between), after a generated track whose tempo ramps
and jumps, with every beat known, had been put through the analyser.
What a grid has to do there is checked: a tempo that holds
is one straight grid; a climb from 120 to 128 and a jump from 128 to
106 are followed on every kick (a bar after the jump allowed); 87 then
174 stays on the pulse, counted at either tempo.

What a grid does not do is recorded as it comes out, so that a change
shows. The tempo curve looks for a window's period from 0.78 to 1.28 of
the track's own beat, on purpose: at two thirds, three quarters, four
thirds and three halves of a beat a rhythm repeats too, and those are
no change of tempo. A stretch at a tempo outside that is heard at one
of those relatives where the track is followed (90 after 124 is held
at 135, and 174 at 130). On a track of two halves it is not heard at
all: 140 then 90, and 128 then 100 (a beat exactly 1.28 times as long,
the edge), each get one straight grid at the first tempo over the
whole track, sure of itself at 0.92 and 0.88. The windows of the half
out of range have no rhythm as the curve hears them, so they do not
count when the straight grid is asked whether it explains the track,
and the half it cannot hear passes for a breakdown.

Two things follow, neither done: a stretch with clear hits and no
rhythm in range should be given a tempo of its own (the track's tempo
estimate on that stretch alone, taken when its grid then sits on the
hits), and a grid should be able to say where it is in doubt, stretch
by stretch, where one confidence for the track hides a half that is
wrong.
### The club stick's leftovers one by one, and that a tempo that holds keeps its straight grid

What was left against us on the club stick's tuning half (the tracks
over 10 ms off that nobody has heard, and the ones whose grid follows)
was looked at track by track, against the audio itself and by no
analyser of ours: the audio in a low band (40 to 150 Hz, a kick's body)
and a high one (2 to 8 kHz, the clicks), each band's rise folded over
rekordbox's beats in stretches of 30 s, and where our beats lie on the
same scale.

- Row 411, 80 ms after rekordbox's and running apart: the audio is at
  126.000 BPM in every stretch, rekordbox has 126.017, and its line is
  55 ms early at the start and 100 ms at the end. Ours holds its place
  on the kicks. Rekordbox's tempo is a hair off there.
- Row 666, followed, 125 ms off: one tempo all through and a jump of
  about a third of a beat across a breakdown. Our followed grid stays
  30 ms before the kick's body on both sides of it; rekordbox's one
  straight grid is off after the breakdown.
- Rows 216 and 626 (one recording twice), followed, 118 ms early: ours
  is wrong. The kicks stay on rekordbox's beats all through (the low
  band 13 ms after its line in every stretch that has them); the
  loudest hits are on the off-beat and on the sixteenth before the
  beat, and the grid goes to the sixteenth. Its straight grid has the
  same fault, 104 and 115 ms early: over the whole track the onsets
  from 70 Hz weigh most on the sixteenth. Open.
- Rows 594 and 505 (one recording twice), 18 ms late: ours is on the
  body, the click of these kicks lies 18 to 20 ms before our line and
  rekordbox is on it. The click setting saw it at the edge of its 20 ms
  and did not move: 40 of the 341 stronger beats click at the grid, and
  the places differ by 11 ms. Open.

**The click setting, asked further out.** Of the 1,178 straight grids on
rekordbox's beat on the two electronic tuning halves, 1,004 have a
click that half of their stronger beats agree on within 2.5 ms when the
click is looked for 45 ms either way and not 20; on 965 of them it lies
within 2 ms of our line. Six have it 14 to 20 ms before the line: rows
594 and 505, where rekordbox is on that click, and four more (three
recordings) where rekordbox is with our line and the click is before
both. Ten have it 7 to 33 ms after the line, four of them the long
kicks Sebastian heard as ours right: there the click of this band is at
rekordbox's place and his ear took our earlier one. So a grid that went
all the way to a clear click before it would leave rekordbox's place on
three recordings to reach it on one. That is for the ear to say, and it
is not built.

**The low end does not say where the beat is.** The same low band folded
over our own beats, for the 1,236 straight grids of those halves: where
our grid is on rekordbox's beat (1,121 tracks) the low end's fullest
30 ms lies 29 ms after our line at the middle track (a quarter of them
within 16 ms, a quarter beyond 47). It has more of its rise at our line
than half a beat on on 944 of them, cannot say on 160 and has more half
a beat on on 17; and on 76 it is fullest a quarter of a beat from a
grid that is right: bass lines. On the tracks half a beat out, where
the low end is on our line he said ours every time he decided (the
collection 15 of 15 from pictures, the club stick 10 of 10 by ear);
where it is on rekordbox's line he still said ours on 6 of 9. No rule
comes of it, for half a beat or for the sixteenth of rows 216 and 626.

**A tempo that holds keeps its straight grid** (GridRevision 6). On the
six tuning halves 424 tracks are followed. The lab's runs had 394 of
them (the first variety list by its tuning half only), and on 78 of
those the tempo curve wanders by three thousandths at most: a drum
machine. Their straight grid explains under 85 percent of the windows
because for stretches the loudest hits lie between the beats, and the
follower goes after those: three such tracks of the collection end half
a beat out. A drum machine keeps time through such a stretch, and so
does a straight grid. What following is still for where the tempo holds
is a jump, as on row 666.

Four forms were tried before the one that is in, each on every one of
the 394 (a run with all of them kept straight gives the other grid of
each):

| a track whose tempo holds is followed | in line with rekordbox's grid, of 394 | within 3 ms |
|---|---|---|
| as it was: where the windows say so | 267 | 106 |
| never | 262, and row 666 lost | 104 |
| where the followed grid sits tighter by a tenth | 269 | 112 |
| where it has a tenth more of all its beats on a hit | 267 | 110 |
| tighter by a tenth, or the track goes on without its straight grid's hits (what is in) | 269 | 112 |

The third reads a grid by the beats that have a hit, and a generated
track showed what that misses: a drum machine that pauses for a number
of beats that is not whole, with nothing else playing, has every later
beat of its straight grid between two kicks, where no hit is near, and
the grid reads as tight. The fourth counts those beats against it and
so rewards the fault itself: a grid that hops to wherever hits are has
more of its beats on one. What tells a jump from a hop is that after a
hop the straight grid has its hits again. So the choice, where the
tempo holds: the track is followed if the followed grid sits tighter by
a tenth (the straight grid's hits lie in two places), or if the track
goes on without the straight grid's hits for good: over a tenth of the
followed grid's beats are on a hit before the first or after the last
beat of the straight grid that is on its own. The second is asked only
of the track that the windows do not explain: asked of the tracks
between three quarters and 85 percent too, it followed two straight
grids off rekordbox's beat (one of the collection, one of the club
stick).

Against the analyser as it was, every track of the six sets:

| | tuning halves | held-back halves |
|---|---|---|
| grids that change | 10 of 2,020 | 14 of 2,005 |
| collection: within 3 ms | 621, then 625 of 751 | 574, then 577 of 724 |
| collection: half a beat out | 37, then 34 | 36, then 36 |
| club stick: within 3 ms | 403, then 404 of 535 | 430, then 433 of 554 |
| second playlist: within 3 ms | 43, then 44 of 126 | 32, then 32 of 105 |
| CD rips: within 3 ms | 124, then 124 of 368 | 116, then 115 of 362 |
| all six: within 10 ms | 1,500, then 1,503 | 1,504, then 1,505 |

Every changed grid goes from followed to straight; none goes the other
way. The ten of the tuning halves: collection rows 35486473, 169979209
and 55475211 from half a beat out onto rekordbox's beat (within 1 ms,
6 ms and 1 ms), collection row 82751948 from a grid that ran 545 ms
apart to 1 ms (he had taken the followed one for ours from pictures;
against the audio the kicks hold their place on rekordbox's line all
through), collection row 195589969, club row 1095 and second-playlist
row 214047226 from 4 or 5 ms off to about 1 ms and less; CD rip
174982905 from another tempo to
rekordbox's tempo 132 ms early, which is as wrong; indie row 218063527
unchanged in kind; and indie row 67867467 the worse for it, 15 ms after
rekordbox's where its followed grid was 5 ms after: its hits begin
softly, its followed grid had each beat on its own onset, and the
straight grid sits on the body, where the click setting takes it
another 4 ms later. That is the fault of rows 594 and 505 again, and
not this rule's.

What the library's test holds of this, each broken once in a copy of
the library to see the test fail by the check meant: the rule itself (a
generated drum machine under a snare between the beats for a third of
the track is followed without it, with 362 of its 619 kicks on a beat,
or none); that a jump is still followed, by its two ways (a pause of
12.08 beats by the tightness, pauses of 4.25, 8.3 and 16.37 by the
track going on without the straight grid's hits); and that a twentieth
of a track without kicks at its end is no such going on. What it does
not hold: where "holds" ends (with every tempo taken to hold, the
generated tracks pass; asked by the tightness alone, that was in line
on 269 of the 394 and within 3 ms on 115, so the limit is a caution
and not a finding), and
that the tracks between three quarters and 85 percent are not asked
whether they go on without their straight grid (the two tracks that
showed it are real music).

**Onto the integration branch.** When the two changes (the curve that
measures sharply, GridRevision 5, and this one) were put onto the
integration branch, each was run once over 3,920 grids (all six sets,
both halves) and compared with its run from before the rebase: tag
rev5int against sharp5, and tag rev6int against both1 (the benchmark's
closer/hit/<tag>-<set>.tsv on miro, compared with closer/rev_same.py).
Each run has 3,919 of the 3,920 grids byte for byte the same. The one
apart is in both runs the FLAC whose decoding differed between Qt's
decoder and the FFmpeg decoder in the decoder check of 29 November. That
this is why its grid differs is inferred from that check and was not
looked at again here.

### A followed grid holds a tempo for a stretch (GridRevision 7)

A Denon player shows the tempo between the beat it plays and the next,
and a followed grid had each beat on its own hit: on a track with a live
drummer the display jumped by up to 5 BPM from beat to beat (#242).
calmed() in grid.cpp now takes the nearest times for which the changes of
the beat length, summed over the track, are small (an L1 trend filter):
a tempo holds for a stretch and then steps. An average over some beats
was tried and smears a real step from 120 to 128 by 19 ms and more. The
PQTZ tempos come from the same beats.

Revision 6, then 7, as built, on the 768 tracks followed in both halves
(medians over the tracks; "right" is four beats in five that close to
rekordbox):

| | right at 10 ms | right at 20 ms | beats per tempo | usual change, BPM | 95 of 100 changes under | largest change |
|---|---|---|---|---|---|---|
| tuning | 70, 70 | 159, 182 | 1.06, 3.10 | 4.02, 1.00 | 12.69, 2.80 | 24.13, 9.69 |
| held back | 69, 69 | 151, 180 | 1.06, 3.09 | 3.82, 1.00 | 12.90, 2.77 | 25.01, 10.02 |

By set, both halves together, right at 10 ms and at 20 ms: CD rips 83 to
72 and 187 to 221; club 2 to 10 and 13 to 17; collection 2 to 2 and 4 to
6; indie 16 to 20 and 41 to 45; first variety list 15 to 15 and 23 to 27;
second 21 to 20 and 42 to 46. So the CD rips lose at 10 ms what the
others gain. The lines are 4.3 ms off where they were, and 14.5 ms at the
95th percentile. The 3,152 straight grids are byte for byte what they
were.

The strength (7) is the highest tried that keeps the count at 10 ms: 10
gave 67 on the tuning half and 20 gave 63 (59 for 69 held back). By ear,
blind, on ten tracks with strengths 0, 5 and 20, no click was better or
worse than another (six times all fine, four times cannot tell).

A Denon player also takes a track's tempo from the first stretch of its
grid and writes it over bpmAnalyzed. Where that stretch is no tempo that
holds (under 16 beats), the beats before the first one are now at the
usual tempo (domain::LeadIn). Grids already on a stick stay as they are
until Analyse again, and the player's own bpmAnalyzed no longer counts as
a change made by hand.

### A step near an end of the track is followed (GridRevision 8)

A track that went to another tempo in its first or last quarter kept the
straight grid of the longer part, with no beat on the kicks of the rest
(#246): above 85 percent of windows explained the followed grid was not
asked. stepsToAnotherTempo() in grid.cpp now asks one thing up to 95
percent: whether there is a stretch of a tenth of the track where the
straight grid fails and another straight grid, at the tempo the followed
beats hold there, does not.

Asking only whether the followed beats hold another tempo does harm. Of
the 3,152 straight grids of the six sets it changes 251: 9 better, 190
worse, right at 20 ms 207 to 89. The stretch is then mostly one where the
follower loses the beat.

As built, no grid changes, straight or followed: 0 of 4,997 tracks (the
six sets, 936 tracks with beats set by people, 140 of Pixabay). So no
real track here has such a step, and what the rule gains is shown on made
tracks only. Those had eight pairs of tempos each, on the kicks (within
15 ms) after the step at:

| | 10 % | 12 % | 15 % | 20 % | 25 % | 75 % | 80 % | 85 % | 88 % | 90 % |
|---|---|---|---|---|---|---|---|---|---|---|
| 200 s | 0 | 2 | 6 | 7 | 7 | 8 | 7 | 6 | 3 | 0 |
| 360 s | 1 | 6 | 7 | 7 | 7 | 8 | 8 | 8 | 7 | 2 |

The time to analyse is the same (300 tracks, twice: 365 and 381 s before,
379 and 366 s after).

### A whole BPM keeps a track straight (a setting, off by default)

By ear the rule is no clear gain, so it is a setting
(`music/analysisPreferWholeBpm`, `GridShape::PreferWholeBpm`), in
Preferences under Analysis, and off unless someone turns it on. With
it off every grid is what it was: GridRevision stays 6. Blind, with and
without the rule, on 21 of the tracks it changes: the rule's grid 5, the
grid without it 4, both 1, neither 2 (7 could not be told, 2 not
answered).

Beside it is a second setting, only static grids
(`music/analysisStaticGridsOnly`, `GridShape::StraightOnly`), off as
well: a track that would be followed keeps the straight grid, at the
whole BPM where both are on and one fits. The stick's analysis ledger
records both with every track (format 3, `analyserSettings`), and
analysis_ledger_status.cpp calls an analysis older where today's settings
could give that track another grid: switching one on says nothing of the
tracks that got one tempo without it.

A public test set (the 140 tracks of Mixxx's draft benchmark, #15763) has
one tempo a track, nearly always a whole number of BPM, and our grid bent
on about 15 of them. With the rule a track that would be followed is asked
whether the straight grid at a whole BPM near its tempo explains it
clearly better than the quarter and half BPMs between do, sits on the
hits nearly as tightly as the followed grid, and is not left behind by a
jump (wholeBpmGrid() in grid.cpp). A track that holds another tempo, more
than 0.4 percent off, for over a tenth of its length is followed all the
same (holdsAnotherTempo()): without that a track going from 120 to 128
halfway was held at 128.

The limits were chosen on the tuning halves; the held-back halves were
looked at once with the rule on paper and once as built. A grid counts as
right here with 80 percent of rekordbox's beats within 10 ms of it, after
one common offset of at most 25 ms. The first number is the rule before
holdsAnotherTempo(), the second with it (worked out from the grids of
that run):

| | tuning halves | held-back halves |
|---|---|---|
| grids that change | 27, 21 | 33, 26 |
| clearly nearer rekordbox's | 11, 8 | 12, 12 |
| clearly further from it | 2, 2 | 6, 5 |
| right, net | +7, +5 | +8, +8 |

All five grids preferred by ear are among those it still changes, and
three of the four that were not. Before holdsAnotherTempo(), 100 of the
public set's 140 tempos were right with the rule and 97 without (with
the range at 78 to 155, 106 and 103), and 217 of the 285 cha cha, rumba
and samba clips of the Ballroom set had a grid good to 20 ms, 219 without.

Nudging a grid that is straight already onto the nearest whole BPM was
tried as well and gained nothing.

What the library's test holds: the rule (kicks nudged off the beat for
two or three stretches in nine), that a jump is still followed (17
checks fail without goesOnWithout()), and that a change of tempo is too.
It does not hold the limit on the tightness, which only real music
showed the need of.

Ranges by genre, against rekordbox's tempos on 209 labelled tracks:
70 to 140 agrees on fewer in every group than the default does (soul and
R&B 14 for 16 of 19, hip-hop 45 for 52 of 59). Only drum and bass gains by
a range: 13 of 16 at 70 to 180, 14 at 88 to 175, 15 at 90 to 180.

## Denon again: the new music, and the players

**Engine DJ Desktop on the new sets** (tuning halves; again one
straight grid on every file; its range 78 to 155). Within 10 ms of
rekordbox's Dynamic grids and steady: second playlist 35 of 126 (ours
64), CD rips 67 of 368 (ours 144). The tempo on equal terms, all
brought to 78 to 155 by octaves: first variety list Engine 97 of 110,
ours 94; second playlist 115 of 126 and 114; CD rips 326 of 368 and
315 (282 before the two changes above). Engine is ahead on the tempo
by a few tracks everywhere, and behind in where the beats are set.

**The players on techno.** A backup of the stick WHALESHARK holds the
grids the players (Prime 4, Go+) made for 953 tracks, 373 of them in
the collection's tuning half; all straight. They are Denon's own
analysis and not rekordbox's taken over: against rekordbox they spread
by milliseconds.

| On those 373 tracks, against rekordbox | Denon's players | Seabass |
|---|---|---|
| Within 3 ms, steady | 213 | 301 |
| 3 to 10 ms, steady | 96 | 38 |
| Over 10 ms off | 34 | 11 |
| Half a beat out | 23 | 17 |
| Another tempo | 0 | 2 |
| Right by Sebastian's decision, else by rekordbox | 327 | 367 |

Denon's grid sits +0.06 ms from rekordbox's at the median, half of the
tracks between -1.9 and +1.8 ms. No track at another tempo: on techno
the players' tempo is not in question.

## The held-back halves, run once

The collection, the second playlist and the CD rips were each split in
two before any tuning; the analyser was tuned on one half only. On 24
November the other halves were run once, with the analyser of commit
373e328e. Only the totals below were read off these runs: no track of
a held-back half was opened, so they can judge a later version too.

| Set | Analyser | Half | Tracks | Within 3 ms, steady | Within 10 ms, steady | Half a beat out | Another tempo | 3 in 4 beats within 10 ms |
|---|---|---|---|---|---|---|---|---|
| Collection | Mixxx method | tuning | 751 | 163 | 361 | 317 | 18 | |
| Collection | Mixxx method | held back | 724 | 188 | 371 | 289 | 11 | |
| Collection | Seabass | tuning | 751 | 591 | 659 | 34 | 6 | |
| Collection | Seabass | held back | 724 | 566 | 627 | 36 | 6 | |
| Second playlist | Mixxx method | tuning | 126 | 17 | 38 | 6 | 30 | 19.8 % |
| Second playlist | Mixxx method | held back | 105 | 12 | 22 | 7 | 25 | 20.0 % |
| Second playlist | Mixxx raw tracker | tuning | 126 | 28 | 57 | 5 | 25 | 25.4 % |
| Second playlist | Mixxx raw tracker | held back | 105 | 18 | 43 | 6 | 21 | 22.9 % |
| Second playlist | Seabass | tuning | 126 | 43 | 64 | 5 | 31 | 33.3 % |
| Second playlist | Seabass | held back | 105 | 31 | 48 | 3 | 18 | 36.2 % |
| CD rips | Mixxx method | tuning | 368 | 27 | 55 | 20 | 80 | 13.6 % |
| CD rips | Mixxx method | held back | 362 | 30 | 67 | 12 | 68 | 13.5 % |
| CD rips | Mixxx raw tracker | tuning | 368 | 84 | 150 | 21 | 60 | 25.5 % |
| CD rips | Mixxx raw tracker | held back | 362 | 79 | 162 | 12 | 61 | 25.4 % |
| CD rips | Seabass | tuning | 368 | 111 | 144 | 11 | 86 | 32.9 % |
| CD rips | Seabass | held back | 362 | 107 | 151 | 9 | 79 | 31.8 % |

The tuning holds on music the analyser has not seen. On the collection
it is within 3 ms of rekordbox on 78.7 % of the tuning half and 78.2 %
of the held-back half, within 10 ms on 87.7 % and 86.6 %, at another
tempo on six tracks of each. On the CD rips the held-back half comes
out a little better than the tuning half (within 10 ms 41.7 % for
39.1 %, another tempo 21.8 % for 23.4 %), on the second playlist a
little worse within 10 ms (45.7 % for 50.8 %) and better on tempo
(17.1 % for 24.6 %); the baseline's rows move the same way there, so
that is the music of the half and not the tuning.

What the held-back halves confirm as well: on the CD rips the raw
tracker of the Mixxx baseline still has rekordbox's tempo on more
tracks than we have (another tempo on 61 for our 79) and is within
10 ms on more (162 for 151), while beat by beat ours is ahead (three
in four beats on 31.8 % of the tracks for 25.4 %).

## Phase 3, in order

1. Done: who is right on the tracks half a beat apart (above). The
   worklist of every track that differs, by kind and by row id, is with
   the private audio.
2. The analyser: the tempo over the whole track to a few thousandths of
   a BPM, the phase from the low band with both half-beat phases
   compared, the beat refined on the transient to the sample, a
   confidence so that an unsure track is flagged. Tuned on the tuning
   half of the collection, judged on the held-back half and on the
   generated tracks.
3. A reference for the music the collection does not have. rekordbox
   is none there; the generated tracks are exact but are not that
   music. Until there is one, the variety list scores the tempo and the
   side of the beat on the tracks where rekordbox agrees with itself.
4. The same tables after every change. A change that moves no number
   is not kept.
