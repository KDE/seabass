// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "domain/stick_speed_advice.hpp"

namespace seabass::infrastructure::system
{

// What Linux's sysfs says of a USB stick and of the computer's USB sockets
// (#351), read from a directory so a test can lay a tree out anywhere.
// Both answer "not known" rather than guess.

// Whether the stick itself can do USB 3: its bcdUSB ("version", 3.00 and up)
// or the SuperSpeed capability in its BOS descriptor ("bos_descriptors": a
// USB 3 stick in a USB 2 port reports 2.10 there, and only the BOS says it
// could do more). A device older than 2.01 has no BOS, so it is USB 2 only.
// `deviceDir` is the stick's own USB device directory, "…/usb1/1-2".
domain::StickSpeedFacts::StickGeneration usbGenerationOf(const std::filesystem::path &deviceDir);

// Whether the computer has a USB socket faster than the connection in use
// (`linkMbps`) other than the one the stick is in. `devicesDir` is
// /sys/bus/usb/devices, `deviceName` the stick's name there ("1-2.3").
// A socket counts when the firmware says it is one a user can plug into
// (the port's connect_type is "hotplug"): a controller with no socket on
// the outside does not. nullopt when a faster controller is there and the
// firmware says nothing about some of its ports.
std::optional<bool> fasterUsbSocketExists(const std::filesystem::path &devicesDir, const std::string &deviceName,
                                          double linkMbps);

}  // namespace seabass::infrastructure::system
