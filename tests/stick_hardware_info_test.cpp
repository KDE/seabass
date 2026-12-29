// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Finding a stick's line in /proc/mounts. The kernel escapes a space in
// the mount point as \040, so a stick called "Stick 1" was never found:
// no device node, no filesystem UUID, and its identity fell back to
// label and size.

#include <cassert>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>

#include "infrastructure/media/volume_label.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "scratch_path.hpp"

using seabass::infrastructure::system::findMountEntry;
using seabass::infrastructure::system::readStickHardwareInfo;
using seabass::infrastructure::system::MountEntry;

namespace
{

MountEntry find(const std::string &mounts, const std::string &mountPoint)
{
    std::istringstream in(mounts);
    return findMountEntry(in, mountPoint);
}

const std::string kOther = "sysfs /sys sysfs rw,nosuid 0 0\n"
                           "/dev/nvme0n1p2 / ext4 rw,relatime 0 0\n";

void aLabelWithASpace()
{
    const std::string mounts = kOther + "/dev/sdb1 /media/sebas/Stick\\0401 vfat rw,nosuid,nodev 0 0\n"
                               + "/dev/sdc1 /media/sebas/MY\\040STICK exfat rw,nosuid,nodev 0 0\n";
    const MountEntry one = find(mounts, "/media/sebas/Stick 1");
    std::cout << "  Stick 1: device '" << one.device << "', type '" << one.filesystem << "'\n";
    assert(one.device == "/dev/sdb1");
    assert(one.filesystem == "vfat");
    assert(!one.rawDeviceMatch);  // the earlier lookup missed it
    const MountEntry mine = find(mounts, "/media/sebas/MY STICK");
    std::cout << "  MY STICK: device '" << mine.device << "', type '" << mine.filesystem << "'\n";
    assert(mine.device == "/dev/sdc1");
    assert(mine.filesystem == "exfat");
    assert(find(mounts, "/media/sebas/Stick").device.empty());
}

void aTrailingSlash()
{
    const std::string mounts = kOther + "/dev/sdb1 /media/sebas/RV2 vfat rw 0 0\n";
    const MountEntry entry = find(mounts, "/media/sebas/RV2/");
    std::cout << "  RV2/: device '" << entry.device << "'\n";
    assert(entry.device == "/dev/sdb1");
    assert(entry.filesystem == "vfat");
    assert(!entry.rawDeviceMatch);
    assert(find(mounts, "/media/sebas/RV2").rawDeviceMatch);
    assert(find(mounts, "/").device == "/dev/nvme0n1p2");
}

void everyEscape()
{
    const std::string mounts = kOther + "/dev/sdd1 /media/sebas/a\\011b\\012c\\134d\\040e vfat rw 0 0\n";
    const MountEntry entry = find(mounts, "/media/sebas/a\tb\nc\\d e");
    std::cout << "  tab, newline, backslash, space: device '" << entry.device << "'\n";
    assert(entry.device == "/dev/sdd1");
    assert(entry.filesystem == "vfat");
    // The escaped text itself is not the mount point.
    assert(find(mounts, "/media/sebas/a\\011b\\012c\\134d\\040e").device.empty());
}

void autofsBeforeTheDevice()
{
    const std::string mounts = kOther + "systemd-1 /mnt/x autofs rw,relatime,fd=48 0 0\n"
                               + "/dev/sdb1 /mnt/x vfat rw,relatime 0 0\n";
    const MountEntry entry = find(mounts, "/mnt/x");
    std::cout << "  autofs then /dev: device '" << entry.device << "', type '" << entry.filesystem << "'\n";
    assert(entry.device == "/dev/sdb1");
    assert(entry.filesystem == "vfat");
    assert(entry.rawDeviceMatch);
    // Only the placeholder: its type, no device.
    const MountEntry pending = find(kOther + "systemd-1 /mnt/z autofs rw 0 0\n", "/mnt/z");
    assert(pending.device.empty() && pending.filesystem == "autofs" && !pending.rawDeviceMatch);
}

void theLastDeviceMountedThere()
{
    const std::string mounts = kOther + "/dev/sdb1 /mnt/y vfat rw 0 0\n" + "/dev/sdc1 /mnt/y exfat rw 0 0\n";
    const MountEntry entry = find(mounts, "/mnt/y");
    std::cout << "  two devices on one mount point: device '" << entry.device << "'\n";
    assert(entry.device == "/dev/sdc1");
    assert(entry.filesystem == "exfat");
}

void notMounted()
{
    const MountEntry entry = find(kOther, "/media/sebas/NOPE");
    assert(entry.device.empty() && entry.filesystem.empty());
    std::cout << "  an unknown mount point finds nothing\n";
}

// Two folders on one disk are two sticks to the test rigs (every QML
// suite copies the fixture stick twice under the scratch root). Neither
// is a mount point, so neither may take the disk's own identity: with the
// volume UUID of the disk they were one library to the edit locks on
// macOS (#189), where Linux knows each by its label and size.
void twoFoldersOnOneDisk()
{
    namespace fs = std::filesystem;
    const fs::path root = seabass::testing::scratchRoot() / "stick_hardware_info";
    fs::remove_all(root);
    fs::create_directories(root / "STICK_ONE");
    fs::create_directories(root / "STICK_TWO");
    const auto one = readStickHardwareInfo(seabass::pathToUtf8(root / "STICK_ONE"), "STICK_ONE");
    const auto two = readStickHardwareInfo(seabass::pathToUtf8(root / "STICK_TWO"), "STICK_TWO");
    const auto disk = readStickHardwareInfo(seabass::pathToUtf8(root), "disk");
    std::cout << "  STICK_ONE '" << one.stickIdentifier << "' (was '" << one.legacyStickIdentifier << "'), STICK_TWO '"
              << two.stickIdentifier << "', the disk '" << disk.stickIdentifier << "'\n";
    fs::remove_all(root);
    assert(!one.stickIdentifier.empty() && !two.stickIdentifier.empty());
    assert(one.stickIdentifier != two.stickIdentifier);
    assert(one.stickIdentifier != disk.stickIdentifier && two.stickIdentifier != disk.stickIdentifier);
    assert(one.stickIdentifier.rfind("STICK_ONE-", 0) == 0 && "a folder is known by its label and size");
    // What an earlier build called each folder, so its backups and
    // history are still found: the one identifier the whole disk had,
    // when there was one. Never the folder's own.
    assert(one.legacyStickIdentifier != one.stickIdentifier && two.legacyStickIdentifier != two.stickIdentifier);
    assert(one.legacyStickIdentifier == two.legacyStickIdentifier && "both folders were the disk");
#if defined(__APPLE__)
    assert(!one.legacyStickIdentifier.empty() && "on macOS that was the volume's UUID");
#endif
}

// The name udev gives a stick, and the one it recorded before #660. The
// values are what libblkid makes of these labels.
void aLabelFromUdev()
{
    using seabass::infrastructure::media::labelFromUdev;
    using seabass::infrastructure::media::recordedLabelMayBe;
    assert(labelFromUdev("MY\\x20STICK", "MY_STICK") == "MY STICK");
    assert(labelFromUdev("MY_STICK", "MY_STICK") == "MY_STICK");
    assert(labelFromUdev("A\\x26B\\x20\\x281\\x29", "A&B_(1)") == "A&B (1)");
    assert(labelFromUdev("CAF\xC3\x89\\x20X", "CAF\xC3\x89_X") == "CAF\xC3\x89 X");
    assert(labelFromUdev("CAF\\x90\\x20X", "CAF__X") == "CAF_ X" && "an old code page's byte");
    assert(labelFromUdev("trail\\x20", "trail") == "trail");
    assert(labelFromUdev("", "MY_STICK") == "MY_STICK" && labelFromUdev("\\x20", "").empty());

    // The identifier made of label and size keeps the spelling it had.
    using seabass::infrastructure::media::labelForIdentifier;
    using seabass::infrastructure::system::isFallbackStickIdentifier;
    assert(labelForIdentifier("MY STICK", "MY\\x20STICK", "MY_STICK") == "MY_STICK");
    assert(labelForIdentifier("Some Folder", "MY\\x20STICK", "MY_STICK") == "Some Folder");
    assert(labelForIdentifier("MY STICK", "", "") == "MY STICK");
    assert(isFallbackStickIdentifier("MY_STICK-1000", "MY STICK") && isFallbackStickIdentifier("MY STICK-1000", "MY STICK"));
    assert(isFallbackStickIdentifier("A-1-1000", "A-1") && isFallbackStickIdentifier("-1000", ""));
    assert(!isFallbackStickIdentifier("A-1-1000", "A") && !isFallbackStickIdentifier("1234-5678", "MY STICK"));
    assert(!isFallbackStickIdentifier("MY_STICK-", "MY STICK") && !isFallbackStickIdentifier("MY_STICK-1000", "OTHER"));

    assert(recordedLabelMayBe("MY_STICK", "MY STICK") && recordedLabelMayBe("my_stick", "MY  STICK", true));
    assert(recordedLabelMayBe("MY_STICK", "MY_STICK") && recordedLabelMayBe("CAF__X", "CAF\xC3\x89 X"));
    assert(!recordedLabelMayBe("MY STICK", "MY_STICK") && "only what was recorded has _ for a space");
    assert(!recordedLabelMayBe("MY_STICK", "MYXSTICK") && !recordedLabelMayBe("MY_STICK", "MY-STICK"));
    assert(!recordedLabelMayBe("MY_STICK", "MY STICK 2") && !recordedLabelMayBe("MY_STICK_2", "MY STICK"));
    assert(!recordedLabelMayBe("my_stick", "MY STICK"));
    assert(!recordedLabelMayBe("", "") && !recordedLabelMayBe("_", ""));
}

}  // namespace

int main(int argc, char **argv)
{
    struct Case
    {
        const char *name;
        void (*run)();
    };
    const Case cases[] = {
        {"space", aLabelWithASpace},
        {"trailing-slash", aTrailingSlash},
        {"escapes", everyEscape},
        {"autofs", autofsBeforeTheDevice},
        {"last-device", theLastDeviceMountedThere},
        {"not-mounted", notMounted},
        {"two-folders", twoFoldersOnOneDisk},
        {"udev-label", aLabelFromUdev},
    };
    // One case by name, for seeing each fail on its own.
    const std::string only = argc > 1 ? argv[1] : "";
    for (const Case &c : cases) {
        if (only.empty() || only == c.name) {
            std::cout << c.name << "\n";
            c.run();
        }
    }
    std::cout << "stick_hardware_info_test: ok\n";
    return 0;
}
