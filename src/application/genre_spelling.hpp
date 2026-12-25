// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <string_view>

namespace seabass::application
{

// When two genres are one for Sync (#368, decision Q2): spellings that
// differ only in letter case or in the blanks around them ("House",
// "house", " HOUSE ") are the same genre, so nothing is asked and nothing
// is written. Every place that decides whether two libraries agree on a
// genre compares through this, the record's companion and the planner
// alike, so they never disagree on what "the same" is.
//
// The text loses the blanks storableText trims (space, tab, CR, LF, NUL)
// at both ends, then is folded as foldedText folds it: combining marks
// composed, letters lowercased over Latin-1, Latin Extended-A, Greek and
// Cyrillic. A letter outside those keeps its case: two genres that differ
// there are two, which asks rather than writes. Blanks inside stay.
//
// The genre kept is never the folded text: a writer keeps the exact
// spelling it was given, and an edit reuses a genre row only on the exact
// spelling.
std::string foldedGenre(std::string_view genre);

bool sameGenre(std::string_view a, std::string_view b);

}  // namespace seabass::application
