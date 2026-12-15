// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief What the library exports: MUSICANALYZE_EXPORT.

#pragma once

/// \def MUSICANALYZE_EXPORT
/// Marks a class or a function as part of the library's binary interface.
/// The library is compiled with every other symbol hidden
/// (`-fvisibility=hidden` and hidden inline functions on GCC and Clang),
/// so what does not carry it cannot be reached from outside a shared
/// build of the library, and the set of exported symbols is the set
/// written down here, in the headers.
///
/// Static is the default and needs no definition at all, so the sources
/// can still be compiled into a project as they are. A shared build
/// defines `MUSICANALYZE_SHARED` for itself and for everyone who uses it,
/// and `MUSICANALYZE_BUILDING` while the library itself is compiled; on
/// Windows that turns the mark into `__declspec(dllexport)` for the
/// library and `__declspec(dllimport)` for its users. On GCC and Clang
/// elsewhere it is default visibility, in a static build as in a shared
/// one, so `nm` on the static library shows what a shared one will
/// export. tests/export_lint_test.cpp holds every public class and
/// function to it.
/// \since 0.11

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(MUSICANALYZE_SHARED)
#if defined(MUSICANALYZE_BUILDING)
#define MUSICANALYZE_EXPORT __declspec(dllexport)
#else
#define MUSICANALYZE_EXPORT __declspec(dllimport)
#endif
#else
#define MUSICANALYZE_EXPORT
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define MUSICANALYZE_EXPORT __attribute__((visibility("default")))
#else
#define MUSICANALYZE_EXPORT
#endif
