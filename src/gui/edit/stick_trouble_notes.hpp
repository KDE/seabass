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

// After a save: whether writes of it under `stickRoot` met an error of the
// device (takeDeviceWriteErrorsUnder), and if so the note for it. Only for a
// stick that is still there some seconds later, the same one, its file
// system still writable: one that was pulled gives the same errors, and a
// damaged FAT gives them too and turns read-only. So only where the system
// tells these apart (Linux). Waits only when there were errors; not for the
// GUI thread.
bool noteWriteErrorsOfSave(const std::string &stickRoot, const std::string &stickLabel,
                           const std::optional<StickWriteKey> &stick);

// What a failed save adds to its error then.
extern const char *const StickGaveWriteErrors;

// Tests: whether the stick counts as still there and writable, at once. An
// empty function puts the real question back.
void setStickStillWritableForTesting(std::function<bool(const std::string &stickRoot)> answer);

// Tests: what stickTroubleNow() answers. An empty function puts the real
// answer back.
void setStickTroubleForTesting(std::function<domain::StickTrouble(const std::string &stickRoot)> answer);

}  // namespace seabass::gui
