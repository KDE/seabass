// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The stick card's "Writes slowly" badge, below the QML: the numbers
// MediaController::slowWriteBadge hands the tooltip (MB/s with one
// decimal place, the month the stick last wrote at its usual speed in
// this port, with the year only when it is another year, and the other
// port's speed only when there is one), and DetectedStickListModel's
// SlowWriteRole (empty until the request answers, the answer for a
// mounted row only, one dataChanged for that row, gone with the stick).
// No stick is read: the rows are plain values.

#include <QCoreApplication>
#include <QSignalSpy>

#include <iostream>
#include <string>

#include "application/ports/removable_media_locator.hpp"
#include "gui/media_controller.hpp"

using seabass::application::DetectedStick;
using seabass::domain::SlowWriteWarning;
using seabass::gui::DetectedStickListModel;
using seabass::gui::MediaController;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << "\n";
    if (!ok) {
        ++failures;
    }
}

DetectedStick stick(const std::string &label, bool mounted)
{
    DetectedStick s;
    s.devicePath = "/dev/test-" + label;
    s.label = label;
    s.mounted = mounted;
    s.mountPoint = "/media/test/" + label;
    return s;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    std::cout << "slowWriteBadge: this year, no other port\n";
    {
        SlowWriteWarning w;
        w.nowBytesPerSec = 4.26e6;
        w.baselineBytesPerSec = 11.04e6;
        w.baselineUntilUtc = "2026-11-03T21:14:05Z";
        const QVariantMap badge = MediaController::slowWriteBadge(w, 2026);
        check(badge.value("nowMBps").toDouble() == 4.3, "now 4.26 MB/s reads 4.3");
        check(badge.value("wasMBps").toDouble() == 11.0, "was 11.04 MB/s reads 11.0");
        check(badge.value("untilMonth").toString() == "November", "the month, no year in the same year");
        check(!badge.contains("otherMBps"), "no other port, no otherMBps");
    }

    std::cout << "speedAdviceBadge: one kind each, nothing for none\n";
    {
        using seabass::domain::StickSpeedAdvice;
        const QVariantMap slowStick = MediaController::speedAdviceBadge(StickSpeedAdvice::SlowStick, 9.96e6);
        check(slowStick.value("advice").toString() == "slowStick", "slow stick");
        check(slowStick.value("adviceMBps").toDouble() == 10.0, "9.96 MB/s reads 10.0");
        check(!slowStick.contains("nowMBps"), "not mistaken for the stick's own past");
        check(MediaController::speedAdviceBadge(StickSpeedAdvice::UsbTwoStick, 8.0e6).value("advice").toString() == "usbTwoStick",
              "USB 2 stick");
        check(MediaController::speedAdviceBadge(StickSpeedAdvice::SlowPort, 0.0).value("advice").toString() == "slowPort",
              "slow port");
        check(MediaController::speedAdviceBadge(StickSpeedAdvice::None, 5.0e6).isEmpty(), "none: no badge");
    }

    std::cout << "slowWriteBadge: another year, another port\n";
    {
        SlowWriteWarning w;
        w.nowBytesPerSec = 2.0e6;
        w.baselineBytesPerSec = 9.0e6;
        w.baselineUntilUtc = "2025-12-31T23:59:59Z";
        w.otherPortBytesPerSec = 8.75e6;
        const QVariantMap badge = MediaController::slowWriteBadge(w, 2026);
        check(badge.value("untilMonth").toString() == "December 2025", "another year carries the year");
        check(badge.value("otherMBps").toDouble() == 8.8, "the other port's speed, 8.75 MB/s reads 8.8");
    }

    std::cout << "TroubleRole\n";
    {
        using seabass::domain::StickTrouble;
        check(MediaController::troubleWord(StickTrouble::None).isEmpty()
                  && MediaController::troubleWord(StickTrouble::WriteProtectSwitch) == "switch"
                  && MediaController::troubleWord(StickTrouble::CheckFileSystem) == "filesystem"
                  && MediaController::troubleWord(StickTrouble::ProbablyWornOut) == "worn",
              "each trouble has its word");
        DetectedStickListModel model;
        const int role = DetectedStickListModel::TroubleRole;
        model.setSticks({stick("ALPHA", true)});
        check(model.roleNames().value(role) == "trouble", "the role is called trouble");
        check(model.data(model.index(0), role).toString().isEmpty(), "nothing before the request answers");
        QSignalSpy changed(&model, &DetectedStickListModel::dataChanged);
        model.setTrouble("/media/test/ALPHA", "worn");
        check(model.data(model.index(0), role).toString() == "worn" && changed.count() == 1, "the answer, said once");
        model.setSticks({stick("ALPHA", false)});
        check(model.data(model.index(0), role).toString().isEmpty(), "not for a stick that is not mounted");
        model.forgetTrouble("/media/test/ALPHA");
        check(!model.hasTrouble("/media/test/ALPHA"), "gone with the stick");
    }

    std::cout << "SlowWriteRole\n";
    {
        DetectedStickListModel model;
        model.setSticks({stick("ALPHA", true), stick("BETA", false)});
        const int role = DetectedStickListModel::SlowWriteRole;
        check(model.roleNames().value(role) == "slowWrite", "the role is called slowWrite");
        const auto rowOf = [&](const std::string &label) {
            for (int row = 0; row < model.rowCount(); ++row) {
                if (model.data(model.index(row), DetectedStickListModel::LabelRole).toString().toStdString() == label) {
                    return row;
                }
            }
            return -1;
        };
        const int alpha = rowOf("ALPHA");
        const int beta = rowOf("BETA");
        check(alpha >= 0 && beta >= 0, "both rows listed");
        check(model.data(model.index(alpha), role).toMap().isEmpty(), "no answer yet, no badge");
        check(!model.hasSlowWrite("/media/test/ALPHA"), "no answer stored yet");

        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        SlowWriteWarning w;
        w.nowBytesPerSec = 3e6;
        w.baselineBytesPerSec = 10e6;
        w.baselineUntilUtc = "2026-10-01T10:00:00Z";
        model.setSlowWrite("/media/test/ALPHA", MediaController::slowWriteBadge(w, 2026));
        check(changed.count() == 1, "one dataChanged");
        check(changed.count() == 1 && changed.at(0).at(0).toModelIndex().row() == alpha
                  && changed.at(0).at(2).value<QList<int>>() == QList<int>{role},
              "for that row and that role only");
        const QVariantMap shown = model.data(model.index(alpha), role).toMap();
        check(shown.value("nowMBps").toDouble() == 3.0 && shown.value("untilMonth").toString() == "October",
              "the row shows the answer");

        model.setSlowWrite("/media/test/BETA", MediaController::slowWriteBadge(w, 2026));
        check(model.data(model.index(beta), role).toMap().isEmpty(), "an unmounted row shows no badge");

        model.setSlowWrite("/media/test/ALPHA", QVariantMap());
        check(model.data(model.index(alpha), role).toMap().isEmpty(), "a later empty answer takes the badge away");
        check(model.hasSlowWrite("/media/test/ALPHA"), "and counts as answered");

        model.forgetSlowWrite("/media/test/ALPHA");
        check(!model.hasSlowWrite("/media/test/ALPHA"), "forgotten with the stick");
    }

    if (failures != 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all passed\n";
    return 0;
}
