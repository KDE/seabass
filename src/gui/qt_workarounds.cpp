// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/qt_workarounds.hpp"

#include <QByteArray>
#include <QLatin1StringView>
#include <QLoggingCategory>
#include <QtGlobal>

namespace seabass::gui
{

bool jsCollectorFreesLiveObjects(const QVersionNumber &qt)
{
    // Two faults. The first is fixed by qtdeclarative d1050cc9, "QtQml:
    // Reset gcBlocked when resetting the mark stack" (2026-07-08), picked
    // to 6.8, 6.11 and 6.12. The second, QTBUG-149512, came with 6.9.0
    // (e40e9cbbf7) and is fixed by 2fe514c09d, "QmlModels: markObjects()
    // before early return in QQmlObjectModelWrapper", picked to 6.12 only
    // (2e2372a13a, in 6.12.1): an ObjectModel's wrapper that the collector
    // drains after the ObjectModel went does not mark its InternalClass,
    // which is then freed and reused while the wrapper still points to it.
    // Every Menu has an ObjectModel. Neither fault shows when each step
    // runs whole: the object cannot go between marking and draining.
    if (qt < QVersionNumber(6, 8, 0)) {
        return false;  // no incremental collector yet
    }
    if (qt < QVersionNumber(6, 9, 0)) {
        return qt < QVersionNumber(6, 8, 9);
    }
    return qt < QVersionNumber(6, 12, 1);  // the 6.11 line never got the second fix
}

bool keepJsCollectorInOneStep()
{
    // QV4_GC_TIMELIMIT is the collector's time budget per step in
    // milliseconds (default a third of a 60 Hz frame); 0 means no budget,
    // every run finishes in the step that starts it.
    if (qEnvironmentVariableIsSet("QV4_GC_TIMELIMIT")) {
        return false;
    }
    const QVersionNumber running = QVersionNumber::fromString(QLatin1StringView(qVersion()));
    if (!jsCollectorFreesLiveObjects(running)) {
        return false;
    }
    qputenv("QV4_GC_TIMELIMIT", QByteArrayLiteral("0"));
    return true;
}

bool quietQtMultimediaStreamDump()
{
    // A user's or a hunt's own rules win over ours.
    if (qEnvironmentVariableIsSet("QT_LOGGING_RULES")) {
        return false;
    }
    QLoggingCategory::setFilterRules(
        QStringLiteral("qt.multimedia.ffmpeg.mediadataholder.info=false"));
    return true;
}

}  // namespace seabass::gui
