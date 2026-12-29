// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <exception>
#include <string>
#include <vector>

#include "application/ports/progress_reporter.hpp"
#include "application/ports/removable_media_locator.hpp"
#include <chrono>
#include <thread>
#include "application/ports/removable_media_mounter.hpp"
#include "application/ports/usb_formatter.hpp"
#include "application/stick_identity.hpp"
#include "domain/usb_filesystem.hpp"

namespace seabass::application
{

// Orchestration only, no formatting logic of its own -- see UsbFormatter
// for the actual per-platform work. Exists to enforce two safety
// invariants no caller should be able to bypass, both learned from real
// findings while designing this feature (see the approved plan):
//
// 1. Never format a path a caller merely typed or remembered -- re-runs
//    RemovableMediaLocator::onDisk() and only proceeds if wholeDiskPath
//    is still present in the fresh result, the same "never trust a
//    stale/merely-typed path" discipline PdbRowWriter already established
//    for file writes. Present is not enough, though: a device node is
//    handed to whatever is plugged in next (StickIdentity exists because
//    devicePath and mountPoint are reassigned on every replug), so the
//    drive found there must also be the drive the caller chose. Without
//    that, unplugging the stick shown in the list and plugging in
//    another one before pressing Format wipes the second.
// 2. Never start a destructive operation that's already known to fail --
//    checks UsbFormatter::maxSizeFor() *before* unmounting or formatting
//    anything, because on Windows Format-Volume accepts a FAT32 request
//    on an oversized drive at the parameter level and only fails once the
//    disk has already been wiped by the preceding Clear-Disk. Refusing up
//    front means that combination never reaches a destructive call at all.
class FormatUsbStick
{
public:
    FormatUsbStick(RemovableMediaLocator &locator, RemovableMediaMounter &mounter, UsbFormatter &formatter)
        : m_locator(locator), m_mounter(mounter), m_formatter(formatter)
    {
    }

    // chosen: who the drive was when the caller decided to erase it (the
    // identity out of the same detect() the caller listed). Compared
    // against who is at that path now; see sameDrive() below for the
    // blank-drive case, which has no identity to compare and is the
    // commonest reason to format anything.
    bool execute(const std::string &wholeDiskPath, const StickIdentity &chosen, domain::UsbFilesystem fs,
                 const std::string &volumeLabel, std::string &errorMessage, ProgressReporter &progress)
    {
        m_formatState = FormatState::Untouched;
        m_driveGone = false;
        // Only this one: another drive that does not answer holds nothing up
        // (#637). A look that throws, here, ends it with nothing touched.
        const std::vector<DetectedStick> disks = m_locator.onDisk(wholeDiskPath);

        // One disk, one entry per PARTITION: every locator here reports a
        // stick with two filesystems twice, both carrying the same
        // wholeDiskPath and a filesystem UUID of their own. So the
        // identity is checked against every entry for this disk rather
        // than the first one found -- matching only the first refuses a
        // two-partition stick (a Windows installer stick, say) for good,
        // whichever of its partitions the caller happened to list.
        const DetectedStick *target = nullptr;
        bool isTheDriveThatWasChosen = false;
        for (const auto &disk : disks) {
            if (disk.wholeDiskPath != wholeDiskPath) {
                continue;
            }
            if (target == nullptr) {
                target = &disk;
            }
            if (sameDrive(chosen, disk.identity, disk.capacityBytes)) {
                // This entry stands for the disk from here on: its
                // filesystem UUID is the one that was compared.
                if (!isTheDriveThatWasChosen) {
                    target = &disk;
                }
                isTheDriveThatWasChosen = true;
            }
        }
        if (target == nullptr) {
            errorMessage = "That drive is no longer present. Reconnect it and try again.";
            return false;
        }

        if (!isTheDriveThatWasChosen) {
            errorMessage = "The drive at that connection is not the one you chose. Refresh the list and pick it "
                           "again.";
            return false;
        }

        auto maxSize = m_formatter.maxSizeFor(fs);
        if (maxSize && target->capacityBytes > *maxSize) {
            errorMessage = domain::usbFilesystemName(fs) + " can't be created on a drive this large on this "
                           "platform. Choose a different format.";
            return false;
        }

        // Release every currently-mounted partition on this disk before
        // touching anything -- a formatter that tries to repartition a
        // disk with a mounted partition on it will, at best, fail
        // cleanly and, at worst, behave unpredictably. Deliberately
        // release(), not unmount(): this use case keeps operating on the
        // same disk immediately afterwards, and unmount() on Windows
        // physically ejects the media, which leaves it without a usable
        // volume until reinserted -- see the port's comment.
        for (const auto &disk : disks) {
            if (disk.wholeDiskPath != wholeDiskPath || !disk.mounted || disk.devicePath.empty()) {
                continue;
            }
            std::string releaseError;
            if (!m_mounter.release(disk.devicePath, releaseError)) {
                errorMessage = "Couldn't unmount " + disk.devicePath + " first: " + releaseError;
                return false;
            }
        }

        // The formatter says when it reaches a step that changes the disk;
        // a failure after that may leave the drive half formatted (#232),
        // and the caller says so and makes the drive be picked again.
        DiskToFormat diskToFormat;
        diskToFormat.wholeDiskPath = wholeDiskPath;
        diskToFormat.hardwareSerial =
            target->identity.hardwareSerial.empty() ? chosen.hardwareSerial : target->identity.hardwareSerial;
        // Of any partition that has one: an entry without is no word that the
        // disk has none, and the formatter takes it for that (#630).
        diskToFormat.filesystemUuid = target->identity.filesystemUuid;
        for (const auto &disk : disks) {
            if (diskToFormat.filesystemUuid.empty() && disk.wholeDiskPath == wholeDiskPath) {
                diskToFormat.filesystemUuid = disk.identity.filesystemUuid;
            }
        }
        if (diskToFormat.filesystemUuid.empty()) {
            diskToFormat.filesystemUuid = chosen.filesystemUuid;
        }
        diskToFormat.capacityBytes = target->capacityBytes;
        diskToFormat.hasNoPartitions = target->hasNoFilesystem;
        if (!m_formatter.format(diskToFormat, fs, volumeLabel, errorMessage, m_formatState, progress)) {
            // Known gone only when the system no longer lists the disk, or
            // lists another one in its place, which must not be picked for
            // it (#630); a disk still listed may have failed for any reason.
            m_driveGone = true;
            std::vector<DetectedStick> left;
            try {
                left = m_locator.onDisk(wholeDiskPath);
            } catch (const std::exception &) {
                m_driveGone = false;  // not known: what the formatter said stands
            }
            for (const auto &disk : left) {
                const bool another = (!disk.identity.hardwareSerial.empty() && !diskToFormat.hardwareSerial.empty()
                                      && disk.identity.hardwareSerial != diskToFormat.hardwareSerial)
                    || (disk.capacityBytes != 0 && disk.capacityBytes != diskToFormat.capacityBytes);
                if (disk.wholeDiskPath == wholeDiskPath && !another) {
                    m_driveGone = false;
                    break;
                }
            }
            return false;
        }
        // The format worked: whatever goes wrong while mounting below, the
        // drive is not half formatted.
        m_formatState = FormatState::Untouched;

        // Mount what we just made. Until now this returned as soon as the
        // formatter did and left the mounting to the desktop, which is
        // true of a Plasma or Finder session with a device notifier
        // running and false everywhere else: the rig formats a stick
        // headlessly and the drive simply never came back, so every check
        // after it was looking at a stick that was not there. A person
        // who formats a stick inside this app is asking for a stick to
        // use, not for a partition table.
        //
        // Best effort by design. A format that worked is not undone by a
        // mount that did not, and the desktop may well mount it a moment
        // later anyway -- so a failure here is reported through the
        // return value only if the caller asked for the mount point,
        // which nothing does yet, and never turns a successful format
        // into a failed one.
        // Six attempts over three seconds: long enough for udisks to
        // publish a freshly written partition, short enough that a
        // machine where mounting simply is not going to work costs a
        // test three seconds rather than a minute.
        for (int attempt = 0; attempt < 6; ++attempt) {
            std::vector<DetectedStick> made;
            try {
                made = m_locator.onDisk(wholeDiskPath);
            } catch (const std::exception &) {
                return true;
            }
            for (const auto &disk : made) {
                if (disk.wholeDiskPath != wholeDiskPath || disk.devicePath.empty()) {
                    continue;
                }
                if (disk.mounted && !disk.mountPoint.empty()) {
                    return true;
                }
                std::string mountError;
                if (m_mounter.mount(disk.devicePath, mountError)) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        return true;
    }

    // How far the formatter got when the last execute() failed: Begun means
    // the drive may be left half formatted, Busy that it was busy and may or
    // may not be. Untouched after a success, too.
    FormatState formatState() const { return m_formatState; }
    // The last execute() failed in the formatter and the disk was no longer
    // listed afterwards, or another one in its place: it was pulled out or
    // lost its connection.
    bool driveGone() const { return m_driveGone; }

    // "Still the same drive", for a decision that destroys everything on
    // it. StickIdentity::isSameStick() is the rule wherever there is
    // anything to key on; what it cannot answer is the blank unlabelled
    // drive, where it says no to two readings of one drive because
    // neither side has a label, a UUID or a serial. That case is the
    // reason this feature exists, so it is decided here instead: nothing
    // to key on on EITHER side, and the same size, passes. A drive that
    // had nothing and now has a label (someone else's stick in the same
    // port) does not, and neither does the reverse.
    // What this cannot do, said out loud: where the only evidence is a
    // label and a capacity, and the label is one of the port-derived
    // fallbacks a locator uses when a drive offers nothing better (the
    // devnode name on Linux, the PhysicalDrive path on Windows), two
    // same-size blank sticks in the same port compare equal, because
    // nothing observable tells them apart. The check refuses what it can
    // see to be a different drive; it cannot invent evidence, and
    // refusing whenever evidence is thin would refuse every cheap new
    // stick, which is the drive this feature exists to format.
    //
    // Public because the page that offers the drive asks the same
    // question when its list changes under the selection: one rule, one
    // definition, rather than a second opinion in the GUI.
    static bool sameDrive(const StickIdentity &chosen, const StickIdentity &found, std::uint64_t foundCapacityBytes)
    {
        const bool chosenIsAnonymous = chosen.strength() == StickIdentity::Strength::None;
        const bool foundIsAnonymous = found.strength() == StickIdentity::Strength::None;
        if (chosenIsAnonymous || foundIsAnonymous) {
            if (chosenIsAnonymous != foundIsAnonymous) {
                return false;
            }
            // capacityBytes is copied into the identity by every locator,
            // but a caller that built one by hand may not have; the
            // detected capacity is the one to trust for the found side.
            return chosen.capacityBytes == foundCapacityBytes;
        }
        return chosen.isSameStick(found);
    }

private:
    RemovableMediaLocator &m_locator;
    RemovableMediaMounter &m_mounter;
    UsbFormatter &m_formatter;
    FormatState m_formatState = FormatState::Untouched;
    bool m_driveGone = false;
};

}  // namespace seabass::application
