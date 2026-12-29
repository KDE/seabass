// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// With SEABASS_IGNORE_REMOVABLE_MEDIA set, the media factory's locator
// finds nothing, whatever is plugged in. The variable is what keeps the
// test suites off the real sticks (see media_factory.cpp), so the guard
// itself gets a test: an environment variable nobody reads is exactly the
// kind of protection that stops working without anyone noticing.

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "hang_limit.hpp"
#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/media_factory.hpp"

namespace
{
void setVariable(const char *value)  // nullptr unsets
{
#if defined(_WIN32)
    _putenv_s("SEABASS_IGNORE_REMOVABLE_MEDIA", value ? value : "");
#else
    if (value) {
        setenv("SEABASS_IGNORE_REMOVABLE_MEDIA", value, 1);
    } else {
        unsetenv("SEABASS_IGNORE_REMOVABLE_MEDIA");
    }
#endif
}
}  // namespace

int main()
{
    setVariable("1");
    assert(seabass::infrastructure::media::removableMediaIgnored());
    assert(seabass::infrastructure::media::createRemovableMediaLocator()->detect().empty()
           && "ignored: the locator finds nothing");

    // #637: a task that has picked its drive is held up by no other one.
    {
        using namespace seabass::infrastructure::media;
        using seabass::application::DetectedStick;
        setStandInSticksForTesting([] {
            DetectedStick picked;
            picked.mounted = true;
            picked.mountPoint = "/seabass-picked";
            picked.wholeDiskPath = "/dev/seabass-picked";
            picked.identity.filesystemUuid = "PICKED";
            DetectedStick another = picked;
            another.mountPoint = "/seabass-another";
            another.wholeDiskPath = "/dev/seabass-another";
            another.identity.filesystemUuid = "ANOTHER";
            return std::vector<DetectedStick>{another, picked};
        });
        std::set<std::string> asked;
        std::mutex askedMutex;
        setStandInDriveAskedForTesting([&asked, &askedMutex](const std::string &mountPoint) {
            const std::lock_guard<std::mutex> lock(askedMutex);
            asked.insert(mountPoint);
        });
        const auto locator = createRemovableMediaLocator();
        assert(locator->identityAt("/seabass-picked/").filesystemUuid == "PICKED");
        assert(locator->identityAt("/seabass-nowhere").filesystemUuid.empty());
        const auto entries = locator->onDisk("/dev/seabass-picked");
        assert(entries.size() == 1 && entries.front().mountPoint == "/seabass-picked");
        assert(asked == std::set<std::string>{"/seabass-picked"});
        assert(locator->detect().size() == 2 && asked.size() == 2);
        setStandInDriveAskedForTesting({});

        // And the list: one that does not answer keeps its place and is
        // marked, the other is there. It is asked once, however often the
        // drives are listed; and who lists them is told when it answers.
        static std::atomic<bool> silent{true};
        static std::atomic<int> askedSilent{0};
        setStandInDriveAskedForTesting([](const std::string &mountPoint) {
            if (mountPoint == "/seabass-another") {
                ++askedSilent;
                seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
            }
        });
        std::atomic<int> changes{0};
        const auto monitor = createRemovableMediaMonitor();
        monitor->start([&changes] { ++changes; });
        driveListedWithinMs = 300;
        for (int time = 0; time < 3; ++time) {
            const auto listed = locator->detect();
            assert(listed.size() == 2);
            assert(listed[0].mountPoint == "/seabass-another" && listed[0].silent);
            // It answered above, before it went silent.
            assert(!listed[0].unanswered);
            assert(listed[1].mountPoint == "/seabass-picked" && !listed[1].silent && !listed[1].unanswered);
        }
        assert(askedSilent == 1 && "a drive that hangs is not asked again");
        assert(changes == 0);
        driveListedWithinMs = seabass::tests::HangLimitMs;
        silent = false;
        const auto until = std::chrono::steady_clock::now() + seabass::tests::HangLimit;
        while (changes == 0 && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(changes == 1 && "the late answer is announced");
        for (const DetectedStick &stick : locator->detect()) {
            assert(!stick.silent && !stick.unanswered);
        }
        monitor->stop();
        setStandInDriveAskedForTesting({});
        setStandInSticksForTesting({});
        driveListedWithinMs = 3000;
    }

    setVariable("0");
    assert(!seabass::infrastructure::media::removableMediaIgnored() && "\"0\" means not ignored");
    setVariable("");
    assert(!seabass::infrastructure::media::removableMediaIgnored() && "empty means not ignored");
    setVariable(nullptr);
    assert(!seabass::infrastructure::media::removableMediaIgnored() && "unset means not ignored");

    std::cout << "All removable_media_ignored tests passed.\n";
    return 0;
}
