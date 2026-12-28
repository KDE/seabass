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
// is still told. Only reads, and not on the GUI thread.
class UnfinishedSaveCheck : public QObject
{
    Q_OBJECT
    QML_ELEMENT

public:
    using QObject::QObject;

    // Looks again if it is looking already. The answer is looked(); a stick
    // that goes meanwhile gives none.
    Q_INVOKABLE void look(const QString &mountPoint);
    // Drops what is still being looked at.
    Q_INVOKABLE void stop();

    // "unfinished": Undo Last Save has something to put back. "unknown": the
    // note is there and cannot be read. Empty: nothing to say.
    static QString stateOf(const std::string &stickRoot);

signals:
    void looked(const QString &mountPoint, const QString &state);

private:
    std::map<QString, std::unique_ptr<AsyncRequest<QString>>> m_requests;
};

}  // namespace seabass::gui
