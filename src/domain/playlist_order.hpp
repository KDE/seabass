// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace seabass::domain
{

// One library's copy of a playlist, `held`, put into the order of another
// library's, `shown`; both by the key of each entry's file. Returns the
// places in `held`, in their new order, each once: no entry is added or
// lost. A file held several times keeps its copies in the order of the
// shown ones, any beyond those after the last. An entry `shown` has none
// of stays right after the entry it followed, or first.
std::vector<std::size_t> orderFollowing(const std::vector<std::string> &shown, const std::vector<std::string> &held);

}  // namespace seabass::domain
