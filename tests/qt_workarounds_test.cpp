// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Qt's incremental JavaScript collector frees live objects on 6.8.0 to
// 6.8.8 (QTBUG-138621, QTBUG-134687; the storm lane crashed on it in
// Chunk::sweep and in a QQmlType destructor, 7 runs in 10 on the KDE
// desktop style, 0 in 11 with the collector running each step whole) and
// on 6.9.0 to 6.12.0 (QTBUG-149512 as well: tst_OwnRecordings crashed in
// Chunk::sweep in 6 runs of 8 on 6.12.0, 0 in 16 with each step whole,
// #157). This pins which versions the app treats as
// affected and that the switch is thrown exactly then, before any engine
// exists, and never over a value somebody set themselves.

#include <QLoggingCategory>
#include <QVersionNumber>
#include <QtGlobal>

#include <iostream>
#include <string>

#include "gui/qt_workarounds.hpp"

namespace
{

int failures = 0;

void check(bool condition, const std::string &what)
{
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

void affected(int major, int minor, int patch, bool expected)
{
    const QVersionNumber v(major, minor, patch);
    check(seabass::gui::jsCollectorFreesLiveObjects(v) == expected,
          "Qt " + v.toString().toStdString() + (expected ? " frees live objects" : " is fine"));
}

}  // namespace

int main()
{
    // Before the incremental collector: nothing to work around.
    affected(6, 7, 3, false);
    // The incremental collector, before the fix.
    affected(6, 8, 0, true);
    affected(6, 8, 3, true);   // the macOS package's Qt
    affected(6, 8, 8, true);
    affected(6, 8, 9, false);  // the fix in the 6.8 line
    affected(6, 9, 2, true);
    affected(6, 10, 2, true);  // Ubuntu 26.04
    affected(6, 11, 0, true);
    affected(6, 11, 1, true);
    // QTBUG-149512: an ObjectModel's wrapper, drained after its object
    // went, leaves its InternalClass unmarked (6.9.0 to 6.12.0; fixed in
    // 6.12.1 only, never on the 6.11 line).
    affected(6, 11, 2, true);
    affected(6, 11, 3, true);
    affected(6, 12, 0, true);  // the Craft packages' Qt, KDE neon
    affected(6, 12, 1, false);
    affected(7, 0, 0, false);

    // The switch follows the running Qt, and only when nobody set it.
    const QVersionNumber running = QVersionNumber::fromString(QLatin1StringView(qVersion()));
    const bool expectedToAct = seabass::gui::jsCollectorFreesLiveObjects(running);
    qunsetenv("QV4_GC_TIMELIMIT");
    const bool acted = seabass::gui::keepJsCollectorInOneStep();
    check(acted == expectedToAct, "acts on Qt " + running.toString().toStdString() + " iff it is affected");
    check(qEnvironmentVariableIsSet("QV4_GC_TIMELIMIT") == expectedToAct, "QV4_GC_TIMELIMIT set iff affected");
    if (expectedToAct) {
        check(qgetenv("QV4_GC_TIMELIMIT") == "0", "QV4_GC_TIMELIMIT is 0: the collector runs each step whole");
    }

    qputenv("QV4_GC_TIMELIMIT", "5");
    check(!seabass::gui::keepJsCollectorInOneStep(), "a value already set is left alone");
    check(qgetenv("QV4_GC_TIMELIMIT") == "5", "and keeps its value");
    qunsetenv("QV4_GC_TIMELIMIT");

    // Qt Multimedia's FFmpeg prints a stream dump per opened file at info
    // level on its own category; the workaround turns that one level off
    // (#248) and never over a user's own QT_LOGGING_RULES.
    qunsetenv("QT_LOGGING_RULES");
    check(seabass::gui::quietQtMultimediaStreamDump(), "sets the rule when QT_LOGGING_RULES is unset");
    // A category reads the filter rules when it is made, so make these
    // after the call. (A category made before setFilterRules is updated
    // too, but each name has its own category object, so a fresh name
    // always starts unaffected here.)
    const QLoggingCategory ffmpegCat("qt.multimedia.ffmpeg.mediadataholder");
    check(!ffmpegCat.isInfoEnabled(), "the FFmpeg media data holder's info level is off");
    check(ffmpegCat.isWarningEnabled(), "its warnings stay on");
    const QLoggingCategory otherCat("seabass.something");
    check(otherCat.isInfoEnabled(), "an unrelated category keeps its info level");

    qputenv("QT_LOGGING_RULES", "x.debug=true");
    check(!seabass::gui::quietQtMultimediaStreamDump(), "a set QT_LOGGING_RULES is left alone");
    qunsetenv("QT_LOGGING_RULES");

    if (failures == 0) {
        std::cout << "qt_workarounds_test: all checks passed\n";
    }
    return failures == 0 ? 0 : 1;
}
