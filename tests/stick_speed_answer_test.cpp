// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What the stick card is told of a stick's speed (#351), from the real
// history file: the saves' median in the port it is in, the stick against
// its own past first, and the key's hardware facts.

#include <QCoreApplication>

#include <iostream>
#include <string>
#include <vector>

#include "domain/stick_speed_advice.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "infrastructure/local/stick_write_speed_history.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using Gen = domain::StickSpeedFacts::StickGeneration;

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

void saves(const std::string &stick, const std::string &port, double mbps, double bytesPerSec, int count, int firstDay = 1)
{
    std::vector<domain::WriteSpeedSample> samples;
    for (int i = 0; i < count; ++i) {
        const int day = firstDay + i;
        samples.push_back({"2026-12-" + std::string(day < 10 ? "0" : "") + std::to_string(day) + "T10:00:00Z", port, mbps,
                           domain::WriteSpeedSample::kWrite, bytesPerSec});
    }
    infrastructure::local::StickWriteSpeedHistory().append(stick, samples);
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    testing::sandboxSeabassHome(testing::scratchRoot() / "stick_speed_answer" / "home");

    const auto key = [](const std::string &stick, const std::string &port, double mbps, Gen generation,
                        std::optional<bool> faster) {
        return gui::StickWriteKey{stick, domain::StickPort{port, mbps}, generation, faster};
    };

    // Three slow saves at USB 3: a slow stick.
    saves("slow3", "2-1", 5000, 9.0e6, 3);
    {
        const auto answer = gui::stickSpeedAnswerFor(key("slow3", "2-1", 5000, Gen::UsbThreeCapable, false));
        check(!answer.warning, "its first saves are no 'slower than it was'");
        check(answer.advice == domain::StickSpeedAdvice::SlowStick, "slow stick");
        check(answer.medianBytesPerSec == 9.0e6, "with the median it wrote at");
    }
    // Two saves are too few.
    saves("few", "2-1", 5000, 9.0e6, 2);
    check(gui::stickSpeedAnswerFor(key("few", "2-1", 5000, Gen::UsbThreeCapable, false)).advice == domain::StickSpeedAdvice::None,
          "two saves say nothing");
    // A USB 2 stick that is slow, a faster port on the computer.
    saves("two", "1-3", 480, 8.0e6, 4);
    check(gui::stickSpeedAnswerFor(key("two", "1-3", 480, Gen::UsbTwoOnly, true)).advice == domain::StickSpeedAdvice::UsbTwoStick,
          "USB 2 stick");
    check(gui::stickSpeedAnswerFor(key("two", "1-3", 480, Gen::UsbTwoOnly, std::nullopt)).advice == domain::StickSpeedAdvice::None,
          "no faster port known: nothing");
    // A USB 3 stick in a USB 2 port with no saves at all.
    check(gui::stickSpeedAnswerFor(key("fresh", "1-3", 480, Gen::UsbThreeCapable, true)).advice == domain::StickSpeedAdvice::SlowPort,
          "slow port, with no history");
    // Its own past wins: ten fast saves, then five slow ones.
    saves("worse", "2-1", 5000, 40.0e6, 10, 1);
    infrastructure::local::StickWriteSpeedHistory().append(
        "worse", {domain::WriteSpeedSample{"2026-12-10T00:00:00Z", "2-1", 5000, domain::WriteSpeedSample::kBaseline, 40.0e6}});
    saves("worse", "2-1", 5000, 4.0e6, 10, 11);
    {
        const auto answer = gui::stickSpeedAnswerFor(key("worse", "2-1", 5000, Gen::UsbThreeCapable, false));
        check(answer.warning.has_value(), "slower than it was");
        check(answer.advice == domain::StickSpeedAdvice::None, "and no advice beside it");
    }

    if (failures != 0) {
        return 1;
    }
    std::cout << "stick_speed_answer_test: ok\n";
    return 0;
}
