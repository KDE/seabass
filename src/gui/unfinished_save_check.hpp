// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>

#include <map>
#include <memory>

#include "gui/async_request.hpp"

namespace seabass::gui
{

// Whether the last save to a stick finished, by its note there, without
// opening the stick's library (#553): somebody whose stick tools are hidden
// is still told. Only reads the stick, and not on the GUI thread.
class UnfinishedSaveCheck : public QObject
{
    Q_OBJECT
    QML_ELEMENT

public:
    using QObject::QObject;

    struct Found
    {
        // "unfinished": Undo Last Save has something to put back. "unknown":
        // the note, or the backup it names, is there and cannot be read.
        // "busy": something writes to the stick just now, the command line
        // too, and its note is no finding. Empty: nothing to say.
        QString state;
        // Which note this was said of; empty when that cannot be told.
        QString note;
    };

    // Looks again if it is looking already. The answer is looked(), "unknown"
    // for a stick that goes meanwhile. `stickId` is what the stick is known
    // by when it is plugged in again.
    Q_INVOKABLE void look(const QString &mountPoint, const QString &stickId);
    // Drops what is still being looked at.
    Q_INVOKABLE void stop();
    // Says nothing more of the note last looked at there, kept over a
    // restart: a note that cannot be read stays so for good. Another note is
    // told again.
    Q_INVOKABLE void putAway(const QString &mountPoint);

    static Found findingOf(const std::string &stickRoot);

signals:
    void looked(const QString &mountPoint, const QString &state);

private:
    struct Look
    {
        QString stickId;
        QString note;
        std::unique_ptr<AsyncRequest<Found>> request;
    };
    std::map<QString, Look> m_looks;
};

}  // namespace seabass::gui
