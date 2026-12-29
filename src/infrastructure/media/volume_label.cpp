// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/volume_label.hpp"

#include <cctype>
#include <filesystem>
#include <memory>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <unistd.h>
#elif defined(__linux__)
#include <libudev.h>
#include <sys/stat.h>
#endif

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::media
{

std::string decodedUdevLabel(std::string_view encoded)
{
    const auto digit = [](char c) {
        return c <= '9' ? c - '0' : std::tolower(static_cast<unsigned char>(c)) - 'a' + 10;
    };
    std::string label;
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '\\' && i + 3 < encoded.size() && encoded[i + 1] == 'x'
            && std::isxdigit(static_cast<unsigned char>(encoded[i + 2])) != 0
            && std::isxdigit(static_cast<unsigned char>(encoded[i + 3])) != 0) {
            label += static_cast<char>(digit(encoded[i + 2]) * 16 + digit(encoded[i + 3]));
            i += 3;
        } else {
            label += encoded[i];
        }
    }
    return label;
}

std::optional<std::string> mountedVolumeLabel(const std::string &root)
{
    if (volumeLabelForTesting) {
        if (auto label = volumeLabelForTesting(root)) {
            return label;
        }
    }
    if (root.empty()) {
        return std::nullopt;
    }
    std::string label;
#if defined(_WIN32)
    // Only a volume's root: GetVolumeInformationW fails for any other folder.
    if (!pathFromUtf8(root).relative_path().empty()) {
        return std::nullopt;
    }
    std::wstring drive = pathFromUtf8(root).make_preferred().wstring();
    if (drive.back() != L'\\') {
        drive += L'\\';
    }
    wchar_t name[MAX_PATH + 1] = {};
    if (GetVolumeInformationW(drive.c_str(), name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) != 0) {
        label = pathToUtf8(std::filesystem::path(name));
    }
#elif defined(__APPLE__)
    std::error_code ec;
    const std::string folder = pathToUtf8(std::filesystem::canonical(pathFromUtf8(root), ec));
    struct statfs mount = {};
    if (ec || ::statfs(folder.c_str(), &mount) != 0 || folder != mount.f_mntonname) {
        return std::nullopt;
    }
    struct attrlist wanted = {};
    wanted.bitmapcount = ATTR_BIT_MAP_COUNT;
    wanted.volattr = ATTR_VOL_INFO | ATTR_VOL_NAME;
    struct __attribute__((aligned(4), packed))
    {
        u_int32_t length;
        attrreference_t name;
        char text[MAXPATHLEN];
    } answer = {};
    if (::getattrlist(folder.c_str(), &wanted, &answer, sizeof(answer) - 1, 0) == 0) {
        label = reinterpret_cast<const char *>(&answer.name) + answer.name.attr_dataoffset;
    }
#elif defined(__linux__)
    // The root of a volume is on another device than the folder it is in.
    std::filesystem::path folder = pathFromUtf8(root).lexically_normal();
    if (!folder.has_filename()) {
        folder = folder.parent_path();
    }
    struct stat here = {};
    struct stat above = {};
    if (::stat(folder.c_str(), &here) != 0 || ::stat(folder.parent_path().c_str(), &above) != 0
        || here.st_dev == above.st_dev) {
        return std::nullopt;
    }
    const std::unique_ptr<udev, decltype(&udev_unref)> context(udev_new(), &udev_unref);
    if (!context) {
        return std::nullopt;
    }
    const std::unique_ptr<udev_device, decltype(&udev_device_unref)> device(
        udev_device_new_from_devnum(context.get(), 'b', here.st_dev), &udev_device_unref);
    if (device) {
        // Not ID_FS_LABEL: that has "_" for a space.
        if (const char *encoded = udev_device_get_property_value(device.get(), "ID_FS_LABEL_ENC")) {
            label = decodedUdevLabel(encoded);
        }
    }
#endif
    return label.empty() ? std::nullopt : std::optional<std::string>(label);
}

}  // namespace seabass::infrastructure::media
