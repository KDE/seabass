// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/stick_root_scan.hpp"

#include <filesystem>

#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/paths/read_access.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::media
{

namespace fs = std::filesystem;
using application::DetectedStick;

void scanMountedRoot(const std::string &mountPoint, DetectedStick &stick)
{
    std::error_code ec;
    const fs::path root = pathFromUtf8(mountPoint);
    fs::path pdbPath = root / "PIONEER" / "rekordbox" / "export.pdb";
    fs::path engineDbPath = engine::engineMainDatabasePath(root);

    // A library is only found if it can be read: a refused one would be
    // offered to every card and fail on the first click.
    const auto readable = [&stick](const fs::path &file) {
        std::error_code existsEc;
        if (!fs::exists(file, existsEc)) {
            return false;
        }
        if (probeReadAccess(file) == ReadAccess::Denied) {
            stick.libraryAccessDenied = true;
            return false;
        }
        return true;
    };
    if (readable(pdbPath)) {
        stick.rekordboxPath = pathToUtf8(root / "PIONEER");
    }
    if (readable(engineDbPath)) {
        stick.enginePath = pathToUtf8(engine::engineLibraryPath(root));
    }

    // A cheap, top-level-only peek at what's already on the drive -- for
    // the Format USB Stick feature's confirmation step, not a library
    // scan. Capped so a drive with thousands of loose files doesn't turn
    // this into real work; the point is giving a human something
    // recognizable to check against, not an inventory. See
    // application::DetectedStick::rootEntries's own comment for why this
    // exists (a raw disk index/size alone isn't something a person can
    // reliably recognize across reboots and replugs).
    constexpr size_t MaxRootEntries = 8;
    // No skip_permission_denied: with it a refused root lists as empty.
    fs::directory_iterator it(root, ec);
    for (; !ec && it != fs::directory_iterator() && stick.rootEntries.size() < MaxRootEntries; it.increment(ec)) {
        std::error_code entryEc;
        bool isDir = it->is_directory(entryEc);
        std::string name = pathToUtf8(it->path().filename());
        stick.rootEntries.push_back(isDir ? name + "/" : name);
    }
    stick.rootUnlisted = static_cast<bool>(ec);
}

}  // namespace seabass::infrastructure::media
