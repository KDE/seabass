// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>

#include <QString>

// What each running save is doing, and a watchdog that says so when one has
// not moved for a minute (#144: a save on Tumbleweed that never finished, with
// nothing in the log to say where). The worker names its stage and, for every
// change it begins, the change; a thread of its own looks at them once a
// second and, for a save that has made no progress for 60 s, says (and says
// again after every further 60 s) the stage, the change and how many
// descriptors wait to be closed. It changes nothing about the save: it only
// reads, and logs to seabass.save as a warning.
namespace seabass::gui::save_activity
{

// One save on this thread, from its start to its end. Stage and change calls
// on a thread without one do nothing, so a test of the loop alone is
// unaffected.
class Scope
{
public:
    Scope();
    ~Scope();
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};

// Progress: the stage the worker is in ("loop: undo copy"; one that begins "waiting:" is a wait the page
// says, for the stick, for another program's file or for background reads, and is reported as such, not as a
// stall), the change it has begun (1-based `number` of `total`, its id). Each is a sign of life.
void stage(const QString &what);
void change(std::size_t number, std::size_t total, const QString &id);
// The changes are over: later stages name no change.
void changesOver();

// What every running save is doing now, one per line, for a test that
// gives up waiting: "stage ..., change 1201 of 1467 (artwork:engine:1307),
// last progress 12.3 s ago". Empty when none runs.
QString snapshot();

// For tests: how long without progress counts as a stall, how often the
// watchdog looks, and where its messages go besides the log.
void setStallAfterForTesting(std::chrono::milliseconds after, std::chrono::milliseconds tick);
void setStallObserverForTesting(std::function<void(const QString &)> observer);

}  // namespace seabass::gui::save_activity
