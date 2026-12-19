// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>

#include "gui/product_names.hpp"

namespace seabass::gui
{

// The one spelling of each product name, for QML (#358):
// domain/product_names.hpp defines them, FormatLabels.qml hands them on
// to every page, and this singleton is how the QML module reaches the
// domain constants. Listed in the GUI module's sources only, so targets
// that compile GUI files without QtQml never see it.
class ProductNames : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(QString engineDj READ engineDj CONSTANT)
    Q_PROPERTY(QString engineDjLibrary READ engineDjLibrary CONSTANT)
    Q_PROPERTY(QString engineDjOs READ engineDjOs CONSTANT)
    Q_PROPERTY(QString engineDjDesktop READ engineDjDesktop CONSTANT)
    Q_PROPERTY(QString rekordbox READ rekordbox CONSTANT)

public:
    explicit ProductNames(QObject *parent = nullptr) : QObject(parent) {}

    QString engineDj() const { return productName(domain::product_names::kEngineDj); }
    QString engineDjLibrary() const { return productName(domain::product_names::kEngineDjLibrary); }
    QString engineDjOs() const { return productName(domain::product_names::kEngineDjOs); }
    QString engineDjDesktop() const { return productName(domain::product_names::kEngineDjDesktop); }
    QString rekordbox() const { return productName(domain::product_names::kRekordbox); }
};

}  // namespace seabass::gui
