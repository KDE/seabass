// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Errors the device gives while a save writes (#364): which count, and that
// they are held against the stick only while it is still there and writable.

#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>

#include "gui/edit/stick_trouble_notes.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/stick_trouble_history.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

}  // namespace

int main()
{
    const fs::path dir = seabass::testing::scratchRoot() / "seabass_stick_write_errors_test";
    fs::remove_all(dir);
    fs::create_directories(dir / "STICK");
    fs::create_directories(dir / "STICK2");
    const std::string stick = pathToUtf8(dir / "STICK");
    const std::string other = pathToUtf8(dir / "STICK2");
    const auto file = [](const std::string &folder) { return folder + "/a.bin"; };
    const auto failWith = [](std::errc code) {
        infrastructure::setDirectorySyncFailureForTests(
            [code](const std::string &) { return std::make_error_code(code); });
    };

    failWith(std::errc::no_space_on_device);
    infrastructure::writeFileDurablyAtomic(file(stick), "x");
    failWith(std::errc::permission_denied);
    infrastructure::writeFileDurablyAtomic(file(stick), "x");
    check(infrastructure::takeDeviceWriteErrorsUnder(stick) == 0, "a full stick or a missing permission is no error of the device");

#if !defined(_WIN32)
    failWith(std::errc::io_error);
    infrastructure::writeFileDurablyAtomic(file(other), "x");
    check(infrastructure::takeDeviceWriteErrorsUnder(stick) == 0, "the error of a stick whose name only begins the same");
    check(infrastructure::takeDeviceWriteErrorsUnder(other) == 1 && infrastructure::takeDeviceWriteErrorsUnder(other) == 0,
          "counted under its own, and once");

    const gui::StickWriteKey key{"test-stick-write-errors", {}};
    const auto notes = [&]() {
        return infrastructure::local::StickTroubleHistory().forStick(key.stickIdentifier).size();
    };
    const std::size_t before = notes();
    gui::setStickStillWritableForTesting([](const std::string &) { return false; });
    infrastructure::writeFileDurablyAtomic(file(stick), "x");
    check(!gui::noteWriteErrorsOfSave(stick, {}, key) && notes() == before, "a stick that was pulled is not worn out");
    gui::setStickStillWritableForTesting([](const std::string &) { return true; });
    check(!gui::noteWriteErrorsOfSave(stick, {}, key), "and its errors are not kept for the next save");
    infrastructure::writeFileDurablyAtomic(file(stick), "x");
    check(!gui::noteWriteErrorsOfSave(stick, {}, std::nullopt), "nor one that cannot be told from another");
    infrastructure::writeFileDurablyAtomic(file(stick), "x");
    check(gui::noteWriteErrorsOfSave(stick, {}, key) && notes() == before + 1, "one that is still there is noted");
    gui::setStickStillWritableForTesting({});
#endif

    infrastructure::setDirectorySyncFailureForTests({});
    fs::remove_all(dir);
    std::cout << (failures ? "stick_write_errors_test: FAILED\n" : "stick_write_errors_test: OK\n");
    return failures ? 1 : 0;
}
