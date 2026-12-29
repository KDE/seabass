// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/media_factory.hpp"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "application/path_key.hpp"
#include "infrastructure/media/drive_looks.hpp"

#if defined(_WIN32)
#include "infrastructure/media/windows_removable_media_locator.hpp"
#include "infrastructure/media/windows_removable_media_monitor.hpp"
#include "infrastructure/media/windows_removable_media_mounter.hpp"
#include "infrastructure/media/windows_usb_formatter.hpp"
#elif defined(__APPLE__)
#include "infrastructure/media/diskutil_media_mounter.hpp"
#include "infrastructure/media/macos_disk_arbitration_monitor.hpp"
#include "infrastructure/media/macos_removable_media_locator.hpp"
#include "infrastructure/media/macos_usb_formatter.hpp"
#else
#include "infrastructure/media/linux_removable_media_locator.hpp"
#include "infrastructure/media/linux_udev_media_monitor.hpp"
#include "infrastructure/media/linux_usb_formatter.hpp"
#include "infrastructure/media/udisksctl_media_mounter.hpp"
#endif

namespace seabass::infrastructure::media
{

namespace
{

// A locator that finds nothing, for a process that must not see the
// sticks plugged into this computer: the test suites. tst_PagesCompile
// builds the home page on the real MediaController, and the home page
// scans the first stick it sees, whose Full read then wrote a duration
// cache onto two rig sticks in the middle of a shakedown (2026-09-28).
// A test suite that reads or writes whatever happens to be inserted is
// one plugged-in DJ stick away from a real loss, so the suites run with
// SEABASS_IGNORE_REMOVABLE_MEDIA set (CMakeLists.txt, the QML lanes) and
// every locator this factory hands out then answers empty. The live suite
// (tests/qml-live) wants the real sticks and does not set it.
class StandInMonitor;

struct StandIns
{
    std::mutex mutex;
    std::function<std::vector<application::DetectedStick>()> sticks;
    std::function<void(const std::string &)> onAsked;
    std::vector<StandInMonitor *> monitors;
};

StandIns &standIns()
{
    // Never destroyed: a detect on a worker may outlive main().
    static StandIns *standIns = new StandIns();
    return *standIns;
}

// Finds nothing, or what a test stood in for a stick
// (setStandInSticksForTesting): never a real one.
class NoRemovableMediaLocator : public application::RemovableMediaLocator
{
public:
    std::vector<application::DetectedStick> detect() override
    {
        std::function<void(const std::string &)> onAsked;
        {
            std::lock_guard<std::mutex> lock(standIns().mutex);
            onAsked = standIns().onAsked;
        }
        std::vector<application::DetectedStick> sticks = listed();
        if (!onAsked) {
            return sticks;
        }
        return lookIntoEach(std::move(sticks),
                            [onAsked](application::DetectedStick &stick) { onAsked(stick.mountPoint); });
    }
    // Asks the one drive only, as the real ones do.
    application::StickIdentity identityAt(const std::string &mountPoint) override
    {
        return identityIn(asked(listed(), [&](const application::DetectedStick &stick) {
                              return application::samePath(stick.mountPoint, mountPoint);
                          }),
                          mountPoint);
    }
    std::vector<application::DetectedStick> onDisk(const std::string &wholeDiskPath) override
    {
        return asked(ofDisk(listed(), wholeDiskPath), [](const application::DetectedStick &) { return true; });
    }
    std::optional<application::DetectedStick> onDevice(const std::string &devicePath) override
    {
        return ofDevice(asked(listed(), [&](const application::DetectedStick &stick) { return stick.devicePath == devicePath; }),
                        devicePath);
    }

private:
    static std::vector<application::DetectedStick> listed()
    {
        std::function<std::vector<application::DetectedStick>()> sticks;
        {
            std::lock_guard<std::mutex> lock(standIns().mutex);
            sticks = standIns().sticks;
        }
        return sticks ? sticks() : std::vector<application::DetectedStick>{};
    }
    template <typename Which>
    static std::vector<application::DetectedStick> asked(std::vector<application::DetectedStick> sticks, Which which)
    {
        std::function<void(const std::string &)> onAsked;
        {
            std::lock_guard<std::mutex> lock(standIns().mutex);
            onAsked = standIns().onAsked;
        }
        for (const application::DetectedStick &stick : sticks) {
            if (onAsked && stick.mounted && which(stick)) {
                onAsked(stick.mountPoint);
            }
        }
        return sticks;
    }
};

// Hears no device at all, only announceMediaChangeForTesting().
class StandInMonitor : public application::RemovableMediaMonitor
{
public:
    ~StandInMonitor() override { stop(); }
    void start(std::function<void()> onChange) override
    {
        std::lock_guard<std::mutex> lock(standIns().mutex);
        m_onChange = std::move(onChange);
        auto &monitors = standIns().monitors;
        if (std::find(monitors.begin(), monitors.end(), this) == monitors.end()) {
            monitors.push_back(this);
        }
    }
    void stop() override
    {
        std::lock_guard<std::mutex> lock(standIns().mutex);
        auto &monitors = standIns().monitors;
        monitors.erase(std::remove(monitors.begin(), monitors.end(), this), monitors.end());
        m_onChange = {};
    }
    void changed()
    {
        if (m_onChange) {
            m_onChange();
        }
    }

private:
    std::function<void()> m_onChange;
};

std::unique_ptr<application::RemovableMediaMonitor> systemMonitor()
{
    if (removableMediaIgnored()) {
        return std::make_unique<StandInMonitor>();
    }
#if defined(_WIN32)
    return std::make_unique<WindowsRemovableMediaMonitor>();
#elif defined(__APPLE__)
    return std::make_unique<MacDiskArbitrationMonitor>();
#else
    return std::make_unique<LinuxUdevMediaMonitor>();
#endif
}

// What the system announces, and a drive listed as silent that has answered
// (#637): whoever lists the drives lists them again for both.
class MonitorWithLateDrives : public application::RemovableMediaMonitor
{
public:
    ~MonitorWithLateDrives() override { stop(); }
    void start(std::function<void()> onChange) override
    {
        stop();
        m_listener = LateDrives::instance().listen(onChange);
        m_system->start(std::move(onChange));
    }
    void stop() override
    {
        LateDrives::instance().forget(m_listener);
        m_listener = 0;
        m_system->stop();
    }

private:
    std::unique_ptr<application::RemovableMediaMonitor> m_system = systemMonitor();
    int m_listener = 0;
};

}  // namespace

bool removableMediaIgnored()
{
    const char *value = std::getenv("SEABASS_IGNORE_REMOVABLE_MEDIA");
    return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

std::unique_ptr<application::RemovableMediaLocator> createRemovableMediaLocator()
{
    if (removableMediaIgnored()) {
        return std::make_unique<NoRemovableMediaLocator>();
    }
#if defined(_WIN32)
    return std::make_unique<WindowsRemovableMediaLocator>();
#elif defined(__APPLE__)
    return std::make_unique<MacRemovableMediaLocator>();
#else
    return std::make_unique<LinuxRemovableMediaLocator>();
#endif
}

void setStandInSticksForTesting(std::function<std::vector<application::DetectedStick>()> sticks)
{
    std::lock_guard<std::mutex> lock(standIns().mutex);
    standIns().sticks = std::move(sticks);
}

void setStandInDriveAskedForTesting(std::function<void(const std::string &)> onAsked)
{
    std::lock_guard<std::mutex> lock(standIns().mutex);
    standIns().onAsked = std::move(onAsked);
}

void announceMediaChangeForTesting()
{
    if (!removableMediaIgnored()) {
        return;
    }
    std::lock_guard<std::mutex> lock(standIns().mutex);
    for (StandInMonitor *monitor : standIns().monitors) {
        monitor->changed();
    }
}

std::unique_ptr<application::RemovableMediaMonitor> createRemovableMediaMonitor()
{
    return std::make_unique<MonitorWithLateDrives>();
}

std::unique_ptr<application::RemovableMediaMounter> createRemovableMediaMounter()
{
#if defined(_WIN32)
    return std::make_unique<WindowsRemovableMediaMounter>();
#elif defined(__APPLE__)
    return std::make_unique<DiskutilMediaMounter>();
#else
    return std::make_unique<UdisksctlMediaMounter>();
#endif
}

std::unique_ptr<application::UsbFormatter> createUsbFormatter()
{
#if defined(_WIN32)
    return std::make_unique<WindowsUsbFormatter>();
#elif defined(__APPLE__)
    return std::make_unique<MacUsbFormatter>();
#else
    return std::make_unique<LinuxUsbFormatter>();
#endif
}

}  // namespace seabass::infrastructure::media
