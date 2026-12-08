// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>

#include "gui/linux_desktop.hpp"

namespace seabass::gui
{

// Exposes the platform's current UI font sizes to QML as live,
// NOTIFY-backed properties -- Theme.qml's baseFontPointSize and
// smallestReadablePointSize bind to these.
//
// Deliberately reads QFontDatabase::systemFont() rather than
// QGuiApplication::font(): the latter is the app's own currently-set
// default font, which only reflects the platform theme's real setting
// once something has copied it in there, at some timing this class's
// predecessor (SystemFontWatcher, reverted -- see git history around
// commit d32a548) couldn't rely on. QFontDatabase::systemFont() is a
// direct, live query of the platform theme's current font hint instead,
// with no such "has it been copied in yet" gap. Its SystemFont enum is
// the standard cross-platform primitive for this on every Qt platform
// (QWindowsTheme on Windows, QCocoaTheme on macOS, KDE's own theme
// plugin here), including SmallestReadableFont -- exactly the "Plasma
// smallestFont" floor this exists for, not a KDE-specific concept.
class SystemFontMetrics : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(qreal generalPointSize READ generalPointSize NOTIFY changed)
    Q_PROPERTY(qreal smallestReadablePointSize READ smallestReadablePointSize NOTIFY changed)
    // Stands in for the platform's general font size when above 0, so a
    // test can lay the app out at another system's size: macOS answers
    // 13 where a KDE default answers 10, and every Theme.scaled() length
    // grows with it. Never set by the app itself.
    Q_PROPERTY(qreal generalPointSizeOverride READ generalPointSizeOverride WRITE setGeneralPointSizeOverride NOTIFY
                   changed)
    // The general font in device-independent PIXELS, override included.
    // A point is not the same number of pixels on every platform -- Qt
    // reports a screen as 96 dpi on Linux and Windows and 72 on macOS --
    // so the point NUMBER cannot be used as a cross-platform scale,
    // which is what Theme.iconScale needs. Text is unaffected:
    // font.pointSize converts correctly by itself.
    Q_PROPERTY(qreal generalPixelSize READ generalPixelSize NOTIFY changed)

public:
    explicit SystemFontMetrics(QObject *parent = nullptr);

    // Both always re-query the platform theme fresh rather than
    // returning a cached value -- see this class's own doc comment for
    // why that distinction is exactly what the previous attempt got
    // wrong.
    qreal generalPointSize() const;
    qreal smallestReadablePointSize() const;

    qreal generalPointSizeOverride() const;
    void setGeneralPointSizeOverride(qreal pointSize);

    qreal generalPixelSize() const;

    // What the platform theme answers, put right by linuxFontSizes() once
    // main() has asked for that. A switch, so that the test suite keeps
    // the sizes it was laid out at.
    static FontSizes platformSizes();
    static void setCorrectLinuxSizes(bool correct);

signals:
    void changed();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    qreal m_generalPointSizeOverride = 0;
};

}  // namespace seabass::gui
