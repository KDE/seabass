// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>

#include "domain/stick_speed_advice.hpp"
#include "domain/stick_write_speed.hpp"
#include "gui/edit/save_context.hpp"

namespace seabass::gui
{

// Which stick a save writes and where it is plugged in, as the write
// speed history keys it (infrastructure::local::StickWriteSpeedHistory).
struct StickWriteKey
{
    std::string stickIdentifier;
    domain::StickPort where;
    // What the stick can do and whether the computer has a faster socket
    // (#351); not known where the hardware does not say.
    domain::StickSpeedFacts::StickGeneration generation = domain::StickSpeedFacts::StickGeneration::Unknown;
    std::optional<bool> computerHasFasterPort;
};

// nullopt for a stick known only by the fallback identifier (label and
// size): two sticks of one kind with one name would share one history.
std::optional<StickWriteKey> stickWriteKeyFor(const std::string &stickRoot, const std::string &stickLabel);

// What earlier saves measured of the stick, and the Performance page's
// newest read speed for it (at this link speed if it has one), for the
// save's route choices (FormatWriteSession).
SaveContext::StickWriteCosts loadStickWriteCosts(const StickWriteKey &key);

// Adds a save's measurements to the history, and the port's new baseline
// when there is one. A save that measured nothing adds nothing. Never
// throws: a history that cannot be written costs the next save its
// estimate, not this save its result.
void recordStickWriteMeasurements(const StickWriteKey &key, const SaveContext::WriteMeasurements &measured);

// "Writes slowly" for the stick in the port it is in now, from the history.
std::optional<domain::SlowWriteWarning> slowWriteWarningFor(const StickWriteKey &key);

// What the stick card says of its speed: "Writes slowly" when the stick got
// slower, else the advice for a slow stick or port (#351), from the same
// history and the key's hardware facts.
domain::StickSpeedAnswer stickSpeedAnswerFor(const StickWriteKey &key);

// Tests: the key every lookup answers, in place of the stick's hardware.
// An empty function puts the hardware lookup back.
void setStickWriteKeyLookupForTesting(std::function<std::optional<StickWriteKey>(const std::string &)> lookup);

}  // namespace seabass::gui
