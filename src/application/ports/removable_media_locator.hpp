// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/stick_identity.hpp"

namespace seabass::application
{

// A removable USB drive, mounted or not. Sticks that look like a rekordbox
// and/or Engine export (a single stick commonly carries both side by side)
// have rekordboxPath/enginePath set; that's only possible once mounted.
struct DetectedStick
{
    std::string devicePath;  // e.g. "/dev/sdb1" -- a partition, empty if the whole disk has no partition at all
    std::string mountPoint;  // empty if not currently mounted
    std::string label;
    bool mounted = false;
    // Best-effort, for the UI to show a different icon (BRAINSTORM.md:
    // "show different icon for an SD card for improved clarity") -- not a
    // hard guarantee. See each RemovableMediaLocator implementation's own
    // comment for how (or whether, on that platform) it's actually
    // determined; a locator that can't tell just leaves this false.
    bool isSdCard = false;
    // True for a library the user opened from an ordinary directory (see
    // MediaController::openFolder) rather than one found on removable
    // media: the same rekordboxPath/enginePath, but there is nothing to
    // mount, eject, format or benchmark, and no locator ever produces
    // one -- MediaController merges them into the same list so every page
    // downstream keeps taking a stick and needs no new case.
    bool isFolder = false;
    // A folder library that is the extracted catalogs of a stick backup
    // being browsed (see OpenStickBackup): its analysis files live in the
    // archive, not on disk, and the directory is replaced wholesale on the
    // next open. Read-only by construction, so every card that writes is
    // withheld for it -- an ordinary folder (a restored backup, a copy on
    // an internal disk) is a real library and stays writable. Decided
    // from the marker file in the directory, so it survives a restart.
    bool isBrowsedBackup = false;
    // A library file is there but the system refused to open it (macOS
    // until Seabass is allowed onto removable volumes): its path below
    // stays empty, as for no library, and this says why.
    bool libraryAccessDenied = false;
    // The system does not call this drive removable media: Windows
    // reports it as a fixed disk. Many external USB SSDs and hard drives
    // do (Kingston's among them), and so does a fixed drive that is listed
    // only because it holds a DJ library. Seabass is then not sure it is
    // a stick and not a disk the user keeps other things on, so every
    // operation that erases or overwrites the drive (format, restore,
    // clone onto it) asks the user to confirm that first, on top of its
    // usual confirmation.
    bool reportedFixed = false;
    std::optional<std::string> rekordboxPath;  // the "PIONEER" folder, if export.pdb was found under it
    std::optional<std::string> enginePath;     // the "Engine Library" folder, if Database2/m.db was found under it

    // ---- Added for the Format USB Stick feature -- see the approved
    // plan for why: formatting needs the *whole disk*, not a partition,
    // and must be able to see a drive with no partition table at all
    // (invisible to devicePath/mounted/label above, which all assume an
    // existing filesystem). Populated by every RemovableMediaLocator
    // implementation, not just for sticks that already look like a DJ
    // library. ----

    std::string wholeDiskPath;      // e.g. "/dev/sdb" (Linux) or "\\\\.\\PhysicalDrive1" (Windows)
    std::uint64_t capacityBytes = 0;
    // True when the whole disk has no partition table/filesystem at all
    // (a genuinely blank drive) -- distinct from `mounted`, which only
    // says whether an *existing* filesystem happens to be mounted right
    // now.
    bool hasNoFilesystem = false;
    // A cheap, read-only peek at what's actually on the drive already --
    // top-level file/folder names, capped to a small number by the
    // locator. Deliberately not a full recursive scan (this is meant for
    // "let a human recognize what they're about to erase," not a library
    // scan) and only ever populated when the drive is already mounted
    // (a blank/unpartitioned drive has nothing to list, and this project
    // never mounts something purely to list it). See the plan's
    // "Windows installer stick" near-miss for why this exists: a raw
    // disk index/size alone isn't something a person can reliably
    // recognize across reboots and replugs.
    std::vector<std::string> rootEntries;
    // Mounted, but its top level could not be listed: rootEntries says
    // nothing about it, and the drive is never called empty.
    bool rootUnlisted = false;

    // Did not answer in time when it was looked into (#637). It is there: the
    // system lists it. All else is as it last answered, or when `unanswered`,
    // only what the system knows of it: nothing says what is on it.
    bool silent = false;
    bool unanswered = false;

    // Who this stick is, independent of devicePath/mountPoint -- see
    // StickIdentity. Populated by every locator as far as the platform
    // allows (label and capacityBytes are always copied in, so
    // identity.libraryId() is non-empty for any labelled stick).
    StickIdentity identity;
};

// Port for finding candidate USB sticks without the caller needing to know
// how removable media shows up on the host OS (mount points on Linux,
// drive letters on Windows, ...).
class RemovableMediaLocator
{
public:
    virtual ~RemovableMediaLocator() = default;
    // Asks every drive, and looks into each that is mounted. One that does not
    // answer soon is listed as silent (#637).
    virtual std::vector<DetectedStick> detect() = 0;
    // For a task that has picked its drive, which no other drive may hold up
    // (#637): who is mounted at that place, and the entries of that one disk,
    // as detect() has them but without what is on them. Every real locator
    // answers these without a look at another drive.
    virtual StickIdentity identityAt(const std::string &mountPoint) { return identityIn(detect(), mountPoint); }
    virtual std::vector<DetectedStick> onDisk(const std::string &wholeDiskPath) { return ofDisk(detect(), wholeDiskPath); }
    // The one entry with that devicePath, or none.
    virtual std::optional<DetectedStick> onDevice(const std::string &devicePath) { return ofDevice(detect(), devicePath); }

protected:
    static StickIdentity identityIn(const std::vector<DetectedStick> &sticks, const std::string &mountPoint)
    {
        // The exact spelling first, as in MediaController::lastKnownIdentity().
        for (const bool exact : {true, false}) {
            for (const DetectedStick &stick : sticks) {
                if (stick.mounted && (exact ? stick.mountPoint == mountPoint : samePath(stick.mountPoint, mountPoint))) {
                    return stick.identity;
                }
            }
        }
        return {};
    }
    static std::optional<DetectedStick> ofDevice(const std::vector<DetectedStick> &sticks, const std::string &devicePath)
    {
        for (const DetectedStick &stick : sticks) {
            if (stick.devicePath == devicePath) {
                return stick;
            }
        }
        return std::nullopt;
    }
    static std::vector<DetectedStick> ofDisk(std::vector<DetectedStick> sticks, const std::string &wholeDiskPath)
    {
        std::erase_if(sticks, [&](const DetectedStick &stick) { return stick.wholeDiskPath != wholeDiskPath; });
        return sticks;
    }
};

}  // namespace seabass::application
