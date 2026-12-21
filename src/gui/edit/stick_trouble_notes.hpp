// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>

#include "domain/stick_trouble.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/media/filesystem_health.hpp"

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

// Whether a read of the stick failed, or gave other bytes than a backup
// holds, within domain::NotesCountSeconds (#407): a full restore then
// compares every file that looks unchanged. Never throws: a history that
// cannot be read is logged, and answers no. Not for the GUI thread.
bool readErrorsNoted(const std::optional<StickWriteKey> &stick);

// What a save says of its stick (#364). Made as the save begins, asked once
// when it is over; not for the GUI thread.
//
// A save that FAILED with an error of the device is noted, unless the stick
// is not the very device it was as the save began, or its file system has
// turned read-only (infrastructure::media::mountedDevice()): a stick that
// was pulled gives the same errors, plugged in again or not, and a damaged
// FAT gives them too and turns read-only. So only for FAT and exFAT on
// Linux, where that can be told. The device is asked again some seconds
// later, as a pulled stick fails its writes a moment before it is gone.
// Nothing is written to the stick to find out.
//
// A save without an error, in which a file landed on the stick (its own
// backup or note is one too), is noted
// while a write error stands, so that the stick is let go again
// (domain::standingWriteErrors()).
class SaveStickWatch
{
public:
    SaveStickWatch(std::string stickRoot, std::optional<StickWriteKey> stick);

    // What a save that failed adds to its error, empty for nothing.
    std::string failed();
    // A save that did not fail.
    void landed();

private:
    std::string m_stickRoot;
    std::optional<StickWriteKey> m_stick;
    std::optional<infrastructure::media::MountedDevice> m_before;
    infrastructure::DeviceWriteErrorWatch m_errors;
};

extern const char *const StickGaveAWriteError;
extern const char *const StickGaveWriteErrors;

// Tests: the device at a place, asked without waiting. An empty function
// puts the real question back.
void setMountedDeviceForTesting(
    std::function<std::optional<infrastructure::media::MountedDevice>(const std::string &stickRoot)> answer);

// Tests: the time notes are made and judged at. Empty for the real one.
void setStickTroubleClockForTesting(std::function<std::int64_t()> nowUnix);

// Tests: what stickTroubleNow() answers. An empty function puts the real
// answer back.
void setStickTroubleForTesting(std::function<domain::StickTrouble(const std::string &stickRoot)> answer);

}  // namespace seabass::gui
