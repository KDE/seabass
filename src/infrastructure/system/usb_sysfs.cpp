// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/system/usb_sysfs.hpp"

#include "infrastructure/paths/utf8_path.hpp"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace seabass::infrastructure::system
{

namespace
{

std::optional<std::string> textOf(const fs::path &file)
{
    std::ifstream in(file);
    if (!in) {
        return std::nullopt;
    }
    std::string line;
    std::getline(in, line);
    const auto first = line.find_first_not_of(" \t\r\n");
    const auto last = line.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : line.substr(first, last - first + 1);
}

std::optional<double> numberOf(const fs::path &file)
{
    const auto text = textOf(file);
    if (!text || text->empty()) {
        return std::nullopt;
    }
    try {
        std::size_t used = 0;
        const double value = std::stod(*text, &used);
        return used == text->size() ? std::optional<double>(value) : std::nullopt;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// What a BOS descriptor says: whether it holds a SuperSpeed (0x03) or
// SuperSpeedPlus (0x0A) device capability, or that it is not a whole,
// well-formed descriptor and says nothing. The descriptor is 5 bytes
// (length 5, type 0x0F, total length, number of capabilities) and then each
// capability (length, type 0x10, capability type, ...), filling exactly the
// total length. A garbled or cut one is "not known", never "USB 2 only".
enum class BosAnswer
{
    Malformed,
    NoSuperSpeed,
    SuperSpeed,
};

BosAnswer readBos(const std::vector<std::uint8_t> &bytes)
{
    if (bytes.size() < 5 || bytes[0] != 5 || bytes[1] != 0x0F) {
        return BosAnswer::Malformed;
    }
    const std::size_t total = static_cast<std::size_t>(bytes[2]) | (static_cast<std::size_t>(bytes[3]) << 8);
    if (total != bytes.size()) {
        return BosAnswer::Malformed;
    }
    bool superSpeed = false;
    std::size_t counted = 0;
    for (std::size_t at = 5; at < bytes.size();) {
        const std::size_t length = bytes[at];
        if (length < 3 || at + length > bytes.size() || bytes[at + 1] != 0x10) {
            return BosAnswer::Malformed;
        }
        superSpeed = superSpeed || bytes[at + 2] == 0x03 || bytes[at + 2] == 0x0A;
        ++counted;
        at += length;
    }
    if (counted != bytes[4]) {
        return BosAnswer::Malformed;
    }
    return superSpeed ? BosAnswer::SuperSpeed : BosAnswer::NoSuperSpeed;
}

bool sameFile(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    const fs::path ca = fs::weakly_canonical(a, ec);
    if (ec) {
        return false;
    }
    const fs::path cb = fs::weakly_canonical(b, ec);
    return !ec && ca == cb;
}

// The port directories of a hub, "<hub>/…/<hub name>-port<N>".
std::vector<fs::path> portDirsOf(const fs::path &hub)
{
    std::vector<fs::path> ports;
    const std::string prefix = seabass::pathToUtf8(hub.filename()) + "-port";
    std::error_code ec;
    // The kernel puts them under the hub's interface ("1-0:1.0"), some
    // trees right under the hub.
    for (const auto &entry : fs::directory_iterator(hub, ec)) {
        const std::string name = seabass::pathToUtf8(entry.path().filename());
        if (name.rfind(prefix, 0) == 0) {
            ports.push_back(entry.path());
        } else if (entry.is_directory(ec) && name.find(':') != std::string::npos) {
            std::error_code inner;
            for (const auto &port : fs::directory_iterator(entry.path(), inner)) {
                if (seabass::pathToUtf8(port.path().filename()).rfind(prefix, 0) == 0) {
                    ports.push_back(port.path());
                }
            }
        }
    }
    return ports;
}

bool startsWithUsbBus(const std::string &name)
{
    return name.size() > 3 && name.compare(0, 3, "usb") == 0 && name.find_first_not_of("0123456789", 3) == std::string::npos;
}

}  // namespace

domain::StickSpeedFacts::StickGeneration usbGenerationOf(const fs::path &deviceDir)
{
    using Gen = domain::StickSpeedFacts::StickGeneration;
    const auto version = numberOf(deviceDir / "version");
    if (!version) {
        return Gen::Unknown;
    }
    if (*version >= 3.0) {
        return Gen::UsbThreeCapable;
    }
    // Before 2.01 a device has no BOS descriptor to say anything more.
    if (*version < 2.01) {
        return Gen::UsbTwoOnly;
    }
    std::ifstream bos(deviceDir / "bos_descriptors", std::ios::binary);
    if (!bos) {
        return Gen::Unknown;  // the kernel offers none, or the device has none: not told
    }
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(bos)), std::istreambuf_iterator<char>());
    switch (readBos(bytes)) {
    case BosAnswer::SuperSpeed:
        return Gen::UsbThreeCapable;
    case BosAnswer::NoSuperSpeed:
        return Gen::UsbTwoOnly;
    case BosAnswer::Malformed:
        break;
    }
    return Gen::Unknown;
}

std::optional<bool> fasterUsbSocketExists(const fs::path &devicesDir, const std::string &deviceName, double linkMbps)
{
    // The speed the stick runs at is not known: nothing to be faster than.
    if (linkMbps <= 0.0) {
        return std::nullopt;
    }
    // The socket the stick is in: the stick's root port on its bus, and the
    // port the kernel names as that connector's other half (a USB 3 socket
    // is a USB 2 port and a SuperSpeed port). A name that does not say it
    // ("<bus>-<port>[.<port>...]") leaves that socket unexcluded, and then
    // it could be counted as another: not known.
    std::optional<fs::path> ownPort;
    std::optional<fs::path> ownPeer;
    const auto dash = deviceName.find('-');
    const auto allDigits = [](const std::string &text) {
        return !text.empty() && text.find_first_not_of("0123456789") == std::string::npos;
    };
    if (dash == std::string::npos) {
        return std::nullopt;
    }
    const std::string bus = deviceName.substr(0, dash);
    const auto rootPortEnd = deviceName.find_first_not_of("0123456789", dash + 1);
    const std::string rootPort = deviceName.substr(
        dash + 1, rootPortEnd == std::string::npos ? std::string::npos : rootPortEnd - dash - 1);
    if (!allDigits(bus) || !allDigits(rootPort) || (rootPortEnd != std::string::npos && deviceName[rootPortEnd] != '.')) {
        return std::nullopt;
    }
    {
        const fs::path hub = devicesDir / ("usb" + bus);
        for (const fs::path &port : portDirsOf(hub)) {
            if (seabass::pathToUtf8(port.filename()) == "usb" + bus + "-port" + rootPort) {
                ownPort = port;
                std::error_code ec;
                if (fs::exists(port / "peer", ec)) {
                    ownPeer = port / "peer";
                }
            }
        }
    }

    bool fasterController = false;
    bool someSocketNotTold = false;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(devicesDir, ec)) {
        if (!startsWithUsbBus(seabass::pathToUtf8(entry.path().filename()))) {
            continue;
        }
        const auto speed = numberOf(entry.path() / "speed");
        if (!speed || *speed <= linkMbps) {
            continue;
        }
        fasterController = true;
        for (const fs::path &port : portDirsOf(entry.path())) {
            const auto type = textOf(port / "connect_type");
            if (!type || (*type != "hotplug" && *type != "hardwired" && *type != "not used")) {
                someSocketNotTold = true;
                continue;
            }
            if (*type != "hotplug") {
                continue;
            }
            // Not the socket the stick is in.
            if ((ownPort && sameFile(port, *ownPort)) || (ownPeer && sameFile(port, *ownPeer))) {
                continue;
            }
            return true;
        }
    }
    if (fasterController && someSocketNotTold) {
        return std::nullopt;
    }
    return false;
}

}  // namespace seabass::infrastructure::system
