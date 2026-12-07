// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include "preferences_category_names.hpp"

namespace seabass::gui {

// The names of Preferences' categories for QML, and which one was shown
// last. That is kept in memory only: each start opens on the first.
class PreferencesCategories : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString display READ display CONSTANT)
    Q_PROPERTY(QString cuesAndGrids READ cuesAndGrids CONSTANT)
    Q_PROPERTY(QString analysis READ analysis CONSTANT)
    Q_PROPERTY(QString system READ system CONSTANT)
    Q_PROPERTY(QString last MEMBER m_last NOTIFY lastChanged)

public:
    using QObject::QObject;

    static QString display() { return QString::fromLatin1(PreferencesDisplayName); }
    static QString cuesAndGrids() { return QString::fromLatin1(PreferencesCuesAndGridsName); }
    static QString analysis() { return QString::fromLatin1(PreferencesAnalysisName); }
    static QString system() { return QString::fromLatin1(PreferencesSystemName); }

signals:
    void lastChanged();

private:
    QString m_last;
};

}  // namespace seabass::gui
