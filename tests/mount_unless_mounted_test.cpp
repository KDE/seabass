// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// mountUnlessMounted(): a stick the system mounted is never claimed as
// Seabass's own, so Seabass never ejects it on quit. Found on macOS: a
// stick plugged in while Seabass ran was counted as mounted by Seabass
// (its automatic mount raced the system's, and diskutil said yes either
// way), and quitting Seabass ejected it. The race itself is closed by not
// auto-mounting on macOS at all; this is the check every mount makes.

#include <cassert>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "application/mount_unless_mounted.hpp"

using seabass::application::DetectedStick;
using seabass::application::mountUnlessMounted;

namespace
{

// A locator whose stick is mounted by "the system" from a given look on,
// or never; the stick can also be gone.
struct FakeLocator : seabass::application::RemovableMediaLocator
{
    int looks = 0;
    int mountedFromLook = -1;  // -1: the system never mounts it
    bool present = true;
    bool mountedByMounter = false;
    std::vector<DetectedStick> detect() override
    {
        ++looks;
        if (!present) {
            return {};
        }
        DetectedStick stick;
        stick.devicePath = "/dev/disk4s1";
        stick.mounted = mountedByMounter || (mountedFromLook >= 0 && looks >= mountedFromLook);
        return {stick};
    }
};

struct FakeMounter : seabass::application::RemovableMediaMounter
{
    FakeLocator *locator = nullptr;
    int mounts = 0;
    bool fail = false;
    std::optional<std::string> mount(const std::string &, std::string &error) override
    {
        ++mounts;
        if (fail) {
            error = "no";
            return std::nullopt;
        }
        locator->mountedByMounter = true;
        return std::string("/Volumes/SANDISK_1");
    }
    bool unmount(const std::string &, std::string &) override { return true; }
    bool release(const std::string &, std::string &) override { return true; }
};

struct Rig
{
    FakeLocator locator;
    FakeMounter mounter;
    Rig() { mounter.locator = &locator; }
    seabass::application::MountOutcome run() { return mountUnlessMounted(locator, mounter, "/dev/disk4s1"); }
};

}  // namespace

int main()
{
    // 1. Already mounted (the system got there before the task ran): a
    //    success, and not ours. Nothing is mounted a second time.
    {
        Rig rig;
        rig.locator.mountedFromLook = 1;
        auto outcome = rig.run();
        assert(outcome.success);
        assert(!outcome.mountedHere);
        assert(rig.mounter.mounts == 0);
    }

    // 2. Not mounted by anyone: Seabass mounts it, and it IS ours.
    {
        Rig rig;
        auto outcome = rig.run();
        assert(outcome.success && outcome.mountedHere);
        assert(rig.mounter.mounts == 1);
    }

    // 3. The mount itself fails: not a success, not ours, the error kept.
    {
        Rig rig;
        rig.mounter.fail = true;
        auto outcome = rig.run();
        assert(!outcome.success && !outcome.mountedHere);
        assert(outcome.errorMessage == "no");
    }

    // 4. Gone by the time the task runs: no mount attempted.
    {
        Rig rig;
        rig.locator.present = false;
        auto outcome = rig.run();
        assert(!outcome.success && !outcome.mountedHere);
        assert(rig.mounter.mounts == 0);
    }

    // 5. Another drive does not answer (#637): only the one to be mounted is
    //    asked, never all of them.
    {
        struct OnlyThatOne : FakeLocator
        {
            std::string asked;
            std::vector<DetectedStick> detect() override
            {
                assert(false && "every drive was asked");
                return {};
            }
            std::optional<DetectedStick> onDevice(const std::string &devicePath) override
            {
                asked = devicePath;
                return ofDevice(FakeLocator::detect(), devicePath);
            }
        } locator;
        FakeMounter mounter;
        mounter.locator = &locator;
        const auto outcome = mountUnlessMounted(locator, mounter, "/dev/disk4s1");
        assert(outcome.success && outcome.mountedHere && locator.asked == "/dev/disk4s1");
    }

    // Unmounting keeps trying before it reports a refusal: a stick busy
    // for a moment unmounts on the third attempt and nothing is said.
    {
        struct FlakyMounter : seabass::application::RemovableMediaMounter
        {
            int refusals = 0;
            int calls = 0;
            std::optional<std::string> mount(const std::string &, std::string &) override { return std::nullopt; }
            bool unmount(const std::string &, std::string &error) override
            {
                ++calls;
                if (calls <= refusals) {
                    error = "target is busy (attempt " + std::to_string(calls) + ")";
                    return false;
                }
                return true;
            }
            bool release(const std::string &, std::string &) override { return true; }
        };
        int slept = 0;
        const auto sleep = [&slept](std::chrono::milliseconds) { ++slept; };

        FlakyMounter busyForAMoment;
        busyForAMoment.refusals = 2;
        std::string error = "stale";
        assert(seabass::application::unmountPersistently(busyForAMoment, "/dev/disk4s1", error, 8,
                                                         std::chrono::milliseconds(1), sleep));
        assert(busyForAMoment.calls == 3 && slept == 2 && error.empty() && "the third attempt went through, quietly");

        // Busy for good: every attempt is made, and the last refusal is
        // the one reported.
        FlakyMounter busyForGood;
        busyForGood.refusals = 100;
        slept = 0;
        assert(!seabass::application::unmountPersistently(busyForGood, "/dev/disk4s1", error, 4,
                                                          std::chrono::milliseconds(1), sleep));
        assert(busyForGood.calls == 4 && slept == 3);
        assert(error == "target is busy (attempt 4)");
        std::cout << "case (unmounting tries again before it reports a refusal) OK\n";
    }

    // A refusal the mounter says will last -- rekordbox holding the
    // library open -- is reported at once: no wait cures it, and on a Mac
    // eight attempts made the eject take half a minute to fail.
    {
        struct HeldMounter : seabass::application::RemovableMediaMounter
        {
            int calls = 0;
            std::optional<std::string> mount(const std::string &, std::string &) override { return std::nullopt; }
            bool unmount(const std::string &, std::string &error) override
            {
                ++calls;
                error = "rekordbox has files on this stick open.";
                return false;
            }
            bool release(const std::string &, std::string &) override { return true; }
            bool lastRefusalIsLasting() const override { return true; }
        };
        int slept = 0;
        HeldMounter held;
        std::string error;
        assert(!seabass::application::unmountPersistently(held, "/dev/disk5", error, 8, std::chrono::milliseconds(1),
                                                          [&slept](std::chrono::milliseconds) { ++slept; }));
        assert(held.calls == 1 && slept == 0 && "asked once, no waiting");
        assert(error == "rekordbox has files on this stick open.");
        std::cout << "case (a lasting refusal is reported at once) OK\n";
    }

    std::cout << "mount_unless_mounted_test: all passed\n";
    return 0;
}
