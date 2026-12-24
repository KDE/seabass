// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Joystick and gamepad input for the built-in game.
//
// The game's keyboard handler is the reference: a held direction is a held
// key, a fire button is a held key, a menu choice is Enter. This object
// turns whatever SDL3 reports into the same few events, and QML does the
// rest, so a stick and a keyboard can never drift apart in what they mean.
//
//   held(name, down)   left right up down fire harpoon: level, like a key
//   pressed(name)      choose back pause help, and in menu mode the four
//                      directions with key-repeat
//   deviceRemoved()    a stick was unplugged (the game pauses)
//   deviceAdded()
//
// SDL3 is optional. Without it (SEABASS_HAVE_SDL3 undefined) this class
// still exists, `available` is false and it never emits anything, so the
// QML needs no second code path.
//
// Two kinds of device are told apart by SDL_IsGamepad(): a known gamepad
// has a fixed layout, anything else is a raw joystick (an arcade stick, a
// flight stick) with axis 0/1, the hat and buttons by number. A few sticks
// SDL calls gamepads are opened raw on purpose (kOpenRaw). Both kinds are
// mapped by ONE table at the top of game_controller.cpp.
//
// Tests set SEABASS_TEST_JOYSTICKS in their own main() or initTestCase, so
// that a stick plugged into the machine running them, and someone playing
// on it, never reaches the game. Set to "virtual", only SDL's virtual sticks
// are opened, never a real one, also not one plugged in during the run. Set
// to "virtual-counts-as-real", a virtual stick is taken for a real one too
// and nothing is opened: a test can then feed a stick the game must ignore.
// Unset, as in the app, every stick is opened.

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include <memory>

namespace seabass::gui::game
{

class GameController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    // Only an active controller polls (and has SDL initialised). The game
    // sets it while it is visible.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    // True while the game is in a menu, a screen that is not play: fire
    // then chooses and a direction navigates instead of moving the fish.
    Q_PROPERTY(bool menu READ menu WRITE setMenu NOTIFY menuChanged)
    // SDL3 is compiled in.
    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(int deviceCount READ deviceCount NOTIFY devicesChanged)
    Q_PROPERTY(QString deviceName READ deviceName NOTIFY devicesChanged)
    // Timings in milliseconds. Properties so the tests can shorten them.
    // A one-button stick: how long fire is held before it becomes a harpoon.
    Q_PROPERTY(int harpoonHoldMs READ harpoonHoldMs WRITE setHarpoonHoldMs NOTIFY timingsChanged)
    // How long a pause / help combo is held.
    Q_PROPERTY(int comboMs READ comboMs WRITE setComboMs NOTIFY timingsChanged)

public:
    explicit GameController(QObject *parent = nullptr);
    ~GameController() override;

    bool active() const;
    void setActive(bool active);
    bool menu() const;
    void setMenu(bool menu);
    bool available() const;
    int deviceCount() const;
    QString deviceName() const;
    int harpoonHoldMs() const;
    void setHarpoonHoldMs(int ms);
    int comboMs() const;
    void setComboMs(int ms);

    // One poll step; the timer calls it about 60 times a second. Public so
    // a test can step the controller without waiting for the timer.
    Q_INVOKABLE void poll();

Q_SIGNALS:
    void activeChanged();
    void menuChanged();
    void devicesChanged();
    void timingsChanged();
    void held(const QString &name, bool down);
    void pressed(const QString &name);
    void deviceAdded();
    void deviceRemoved();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace seabass::gui::game
