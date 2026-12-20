// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Linux's sysfs says of a USB stick and the computer's sockets (#351),
// read from a tree laid out here: whether the stick can do USB 3, and
// whether there is a faster socket than the one in use.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "infrastructure/system/usb_sysfs.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::system;
using Gen = seabass::domain::StickSpeedFacts::StickGeneration;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void write(const fs::path &file, const std::string &text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file) << text << "\n";
}

void writeBytes(const fs::path &file, const std::vector<std::uint8_t> &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

// A BOS descriptor holding the given capability types.
std::vector<std::uint8_t> bos(const std::vector<std::uint8_t> &capabilities)
{
    std::vector<std::uint8_t> bytes{5, 0x0F, 0, 0, static_cast<std::uint8_t>(capabilities.size())};
    for (const std::uint8_t type : capabilities) {
        bytes.insert(bytes.end(), {7, 0x10, type, 0, 0, 0, 0});
    }
    bytes[2] = static_cast<std::uint8_t>(bytes.size());
    return bytes;
}

// A root hub with ports, each (name, connect_type, "" or the peer's path).
struct Port
{
    int number;
    std::string connectType;  // "" leaves the attribute out
};

fs::path hubWithPorts(const fs::path &devices, int bus, double mbps, const std::vector<Port> &ports)
{
    const fs::path hub = devices / ("usb" + std::to_string(bus));
    write(hub / "speed", std::to_string(static_cast<int>(mbps)));
    for (const Port &port : ports) {
        const fs::path dir = hub / (std::to_string(bus) + "-0:1.0") / ("usb" + std::to_string(bus) + "-port" + std::to_string(port.number));
        fs::create_directories(dir);
        if (!port.connectType.empty()) {
            write(dir / "connect_type", port.connectType);
        }
    }
    return hub;
}

fs::path portDir(const fs::path &devices, int bus, int number)
{
    return devices / ("usb" + std::to_string(bus)) / (std::to_string(bus) + "-0:1.0")
           / ("usb" + std::to_string(bus) + "-port" + std::to_string(number));
}

// The two halves of a connector name each other, as the kernel's peer link does.
void pair(const fs::path &devices, int highSpeedBus, int superSpeedBus, int number)
{
    fs::create_directory_symlink(portDir(devices, superSpeedBus, number), portDir(devices, highSpeedBus, number) / "peer");
    fs::create_directory_symlink(portDir(devices, highSpeedBus, number), portDir(devices, superSpeedBus, number) / "peer");
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "usb_sysfs_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);

    // The stick: bcdUSB and the BOS descriptor.
    {
        const fs::path usb3 = scratch / "dev3";
        write(usb3 / "version", " 3.00");
        check(usbGenerationOf(usb3) == Gen::UsbThreeCapable, "bcdUSB 3.00 is a USB 3 device");

        const fs::path old = scratch / "dev2";
        write(old / "version", " 2.00");
        check(usbGenerationOf(old) == Gen::UsbTwoOnly, "bcdUSB 2.00 has no BOS and is USB 2 only");

        const fs::path inUsb2Port = scratch / "dev3in2";
        write(inUsb2Port / "version", " 2.10");
        writeBytes(inUsb2Port / "bos_descriptors", bos({0x02, 0x03}));
        check(usbGenerationOf(inUsb2Port) == Gen::UsbThreeCapable, "a USB 3 stick in a USB 2 port says so in its BOS");

        const fs::path plus = scratch / "devplus";
        write(plus / "version", " 2.10");
        writeBytes(plus / "bos_descriptors", bos({0x0A}));
        check(usbGenerationOf(plus) == Gen::UsbThreeCapable, "SuperSpeedPlus counts");

        const fs::path usb2Bos = scratch / "dev2bos";
        write(usb2Bos / "version", " 2.10");
        writeBytes(usb2Bos / "bos_descriptors", bos({0x02}));
        check(usbGenerationOf(usb2Bos) == Gen::UsbTwoOnly, "a BOS with no SuperSpeed capability is a USB 2 stick");

        const fs::path noBos = scratch / "dev2nobos";
        write(noBos / "version", " 2.10");
        check(usbGenerationOf(noBos) == Gen::Unknown, "2.10 and no BOS to read: not told");

        const fs::path cut = scratch / "devcut";
        write(cut / "version", " 2.10");
        writeBytes(cut / "bos_descriptors", {5, 0x0F});
        check(usbGenerationOf(cut) == Gen::Unknown, "a BOS cut short says nothing");

        check(usbGenerationOf(scratch / "nothing") == Gen::Unknown, "no version file: not told");
    }

    // The sockets. Two connectors, each a USB 2 port on usb1 and a SuperSpeed one on usb2.
    {
        const fs::path devices = scratch / "two" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}, {2, "hotplug"}});
        hubWithPorts(devices, 2, 5000, {{1, "hotplug"}, {2, "hotplug"}});
        pair(devices, 1, 2, 1);
        pair(devices, 1, 2, 2);
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::optional<bool>(true),
              "a stick at USB 2 speed: the other connector is faster");
        check(fasterUsbSocketExists(devices, "1-2.3", 480) == std::optional<bool>(true),
              "behind a hub on connector 2: connector 1 is faster");
        check(fasterUsbSocketExists(devices, "2-1", 5000) == std::optional<bool>(false), "already at 5 Gbit/s: nothing faster");
    }
    {
        const fs::path devices = scratch / "one" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}});
        hubWithPorts(devices, 2, 5000, {{1, "hotplug"}});
        pair(devices, 1, 2, 1);
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::optional<bool>(false),
              "the one USB 3 connector is the one the stick is in: no other, no badge");
    }
    {
        const fs::path devices = scratch / "usb2only" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}, {2, "hotplug"}});
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::optional<bool>(false), "no SuperSpeed controller at all");
    }
    {
        const fs::path devices = scratch / "hardwired" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}});
        hubWithPorts(devices, 2, 5000, {{1, "hardwired"}, {2, "not used"}});
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::optional<bool>(false),
              "a fast controller with no socket on the outside does not count");
    }
    {
        const fs::path devices = scratch / "untold" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}});
        hubWithPorts(devices, 2, 5000, {{1, ""}, {2, ""}});
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::nullopt,
              "a fast controller whose ports the firmware does not describe: not told");
    }
    {
        const fs::path devices = scratch / "mixed" / "devices";
        hubWithPorts(devices, 1, 480, {{1, "hotplug"}});
        hubWithPorts(devices, 2, 5000, {{1, ""}, {2, "hotplug"}});
        check(fasterUsbSocketExists(devices, "1-1", 480) == std::optional<bool>(true), "one told hotplug socket is enough");
    }
    check(fasterUsbSocketExists(scratch / "missing", "1-1", 480) == std::optional<bool>(false), "no sysfs: nothing to point at");

    if (failures != 0) {
        return 1;
    }
    std::cout << "usb_sysfs_test: ok\n";
    return 0;
}
