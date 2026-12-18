<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Binary compatibility

musicanalyze follows KDE's policy, "Binary Compatibility Issues With C++"
(https://community.kde.org/Policies/Binary_Compatibility_Issues_With_C%2B%2B).
This page says how the library is built to it and lists the rules a
change is checked against. A change that breaks one of them breaks the
binary interface: it raises SOVERSION, and before 1.0 it can only come
with a new minor version.

## What the library promises

- **SOVERSION.** Before 1.0 the SOVERSION follows the minor version
  (0.12.x is SOVERSION 0.12): every minor version may break the binary
  interface, a patch version never does. From 1.0 on it follows the
  major version. The library target carries that SOVERSION already;
  the shared build itself is ticket #309. The rules below hold from 0.12
  on.
- **Nothing under `experimental`** (the header directory and the
  namespace `musicanalyze::experimental`) is covered: any version may
  change it, its layout included.
- **The exported symbols are what the headers mark.** Every public class
  and function carries `MUSICANALYZE_EXPORT` (export.hpp); the library is
  compiled with every other symbol hidden. `musicanalyze_export_lint`
  holds the headers to that.

## How the library is built for it

- **Classes keep their work behind a pointer.** `Analyzer` has a
  d-pointer: one `std::unique_ptr<Private> d` and nothing else.
  `BeatGridAnalyzer`, `KeyAnalyzer`, `WaveformMeter` and
  `experimental::MixMeter` hold a `std::unique_ptr` to their state and
  their `std::atomic<bool>` cancel flag, and `BeatGridAnalyzer` its
  `CachePolicy` as well: a layout that stays as it is.
  Either way what they hold can change without their size changing.
  Constructor, destructor and moves are out of line; a class holding a
  `std::unique_ptr` cannot be copied. `musicanalyze_abi_test` asserts
  `Analyzer` is the size of one pointer and every class is move-only.
- **Results are plain value structs.** `Analysis`, `BeatGridAnalysis`,
  `TempoRange`, `GridOptions`, `KeyAnalysis`, `MusicalKey`, `Waveform`,
  `WaveformEntry`, `Beat`, `Revisions` (and the experimental `MixMeasures`,
  `MixGridFit`, `GrooveFit`) keep their members public, so a caller can
  read and set them by name. Their layout is part of the binary
  interface: **adding, removing or reordering a member, or changing its
  type, breaks it** and raises SOVERSION. That is the price of results a
  caller can copy, compare and store as plain values.
- **No member function is defined in a class body.** The results'
  member functions (`isValid()`, `operator==`, `TempoRange::normalized()`)
  are compiled in the library, not in the caller, so their meaning can
  change with the library. The export lint fails on a member function
  defined in a class body and on `= default` there; templates such as
  `Flags` are held whole in their header and excepted.
- **Enums say their underlying type** (`int` for the plain ones, what
  they always were; `unsigned` for flag enums) and **may grow**: a value
  added at the end is no break. A caller handles a value it does not know
  (a `default:` branch in a switch over it). The public API has no
  `Count` or `Last` value, which would change with every value added.
  Inside the library every switch over its own enums has no default, so
  `-Wswitch` names each one to update when a value is added.
- **Flag enums** (`experimental::GridRefusal`) are sets of bits:
  `Flags<Enum>` (flags.hpp) holds them, a template held whole in the
  header whose layout is the enum's own unsigned integer and never
  changes. A flag added as the next power of two is no break; a caller
  ignores a bit it does not know.

## Do and don't

What a change may do without breaking the binary interface:

- Add a non-virtual member function to a class, or a new free function
  or class (with `MUSICANALYZE_EXPORT`).
- Add a member to a class's private part (`Analyzer::Private`, or the
  state the other classes point to), or change anything in it: it is
  defined in the library's sources only.
- Add a value at the end of an enum, or a flag as the next unused bit of
  a flag enum (never reuse or renumber one).
- Add a default argument to an existing parameter: callers built before
  pass every argument anyway. But a default argument is compiled into the
  caller, so changing one later reaches only callers built after: treat a
  changed default as a change of behavior, and say so in the CHANGELOG.
- Change the body of a function compiled in the library.
- Add a new overload, where no existing call becomes ambiguous.
- Add `static` data members, nested types, or `inline constexpr`
  constants (but see below on changing one).

What breaks it (raises SOVERSION, and before 1.0 a minor version):

- Add, remove, reorder or retype a member of a public struct, or of a
  class outside its private part.
- Remove, rename or change the parameters, return type or `const` of a
  public function; remove `MUSICANALYZE_EXPORT` from one.
- Add a virtual function, or change the order of virtual functions, or
  add one to a class that had none (none has any now). Override a
  virtual of a base class.
- Make a function inline that was not, or change an existing inline
  function (its old body stays compiled into every caller built before).
  Moving an inline function out of line is no break only where its old
  inline body stays right for the callers that still have it.
- Change the underlying type of an enum, renumber or remove an
  enumerator, or change a flag's bit.
- Change the value of an `inline constexpr` constant whose old value
  stays compiled into callers, where the library relies on the caller
  seeing the new one.
- Change a default member initializer of a public struct (it is compiled
  into the caller that makes the struct).
- Change a template in a header (`Flags`) in a way that changes its
  layout.
- Make a class a template, or a template a class; change a base class.

## Checking it

The guards that run with the library's tests:

- `musicanalyze_export_lint`: every class, struct and function in
  `include/musicanalyze` carries `MUSICANALYZE_EXPORT` (templates, inline
  and constexpr excepted); no member function body or `= default` in a
  class; no public data in a `class`; every enum has an explicit
  underlying type.
- `musicanalyze_abi_test`: `Analyzer` is one pointer, every class is
  move-only, and the plain enums are `int`.
- `musicanalyze_flags_test`: `Flags` at compile time and at run time.

What they cannot see is a struct's layout changing; the CHANGELOG has to
say so, and the SOVERSION has to follow. To compare two builds' binary
interfaces by machine, build both as shared libraries with debug
information and use `abidiff` (libabigail) on the two `.so` files, or
`abi-compliance-checker` with `abi-dumper`. No CI job runs either yet.
