// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>

#include "domain/stick_trouble.hpp"
#include "gui/edit/stick_write_costs.hpp"

namespace seabass::gui
{

// What to say of the stick at `stickRoot` now (#364): what the system
// reports of it, with what went wrong before (StickTroubleHistory). Reads
// sysfs and a local file; not for the GUI thread. A history that cannot be
// read is logged, and the stick judged by what it is now.
domain::StickTrouble stickTroubleNow(const std::string &stickRoot, const std::string &stickLabel, bool isSdCard);

// Keeps one thing that went wrong, or was put right. Never throws: a note
// that cannot be kept is logged. nullopt, a stick that cannot be told from
// another, gets none. The key is the caller's: a repair takes the stick
// away, so it is asked before.
void noteStickTrouble(const std::optional<StickWriteKey> &stick, domain::StickTroubleNote::Event event);

// Tests: what stickTroubleNow() answers. An empty function puts the real
// answer back.
void setStickTroubleForTesting(std::function<domain::StickTrouble(const std::string &stickRoot)> answer);

}  // namespace seabass::gui
