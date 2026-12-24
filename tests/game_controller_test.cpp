// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// GameController driven by SDL3's virtual joysticks: no hardware, no window.

#include "gui/game_controller.hpp"

#include <QtTest>

#include <SDL3/SDL.h>

using seabass::gui::game::GameController;

namespace
{

// Sticks really plugged into the machine, not this test's virtual ones.
// The tests count only their own devices, so a joystick attached to the
// machine running them (or plugged in or pulled during the run) changes
// nothing.
int pluggedIn()
{
    int n = 0;
    int plugged = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    for (int i = 0; ids && i < n; ++i) {
        if (!SDL_IsJoystickVirtual(ids[i])) {
            ++plugged;
        }
    }
    SDL_free(ids);
    return plugged;
}

// An active controller opens every stick, a plugged-in one included; an
// inactive one has none open.
int ownDevices(const GameController &c)
{
    return c.active() ? c.deviceCount() - pluggedIn() : c.deviceCount();
}

// One virtual device, attached and opened for the length of a test.
struct Virtual
{
    SDL_JoystickID id = 0;
    SDL_Joystick *joy = nullptr;

    Virtual(bool gamepad, int buttons, Uint16 vendor = 0, Uint16 product = 0)
    {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.vendor_id = vendor;
        desc.product_id = product;
        desc.type = gamepad ? SDL_JOYSTICK_TYPE_GAMEPAD : SDL_JOYSTICK_TYPE_UNKNOWN;
        desc.naxes = gamepad ? SDL_GAMEPAD_AXIS_COUNT : 2;
        desc.nbuttons = gamepad ? SDL_GAMEPAD_BUTTON_COUNT : buttons;
        desc.nhats = gamepad ? 0 : 1;
        desc.name = gamepad ? "Test Gamepad" : "Test Stick";
        id = SDL_AttachVirtualJoystick(&desc);
        if (id)
            joy = SDL_OpenJoystick(id);
    }
    ~Virtual() { detach(); }
    void detach()
    {
        if (joy)
            SDL_CloseJoystick(joy);
        joy = nullptr;
        if (id)
            SDL_DetachVirtualJoystick(id);
        id = 0;
    }
    void axis(int a, float v) { SDL_SetJoystickVirtualAxis(joy, a, Sint16(v * 32767)); }
    void button(int b, bool down) { SDL_SetJoystickVirtualButton(joy, b, down); }
    void hat(Uint8 h) { SDL_SetJoystickVirtualHat(joy, 0, h); }
};

} // namespace

class GameControllerTest : public QObject
{
    Q_OBJECT

    QStringList log;

    void connectLog(GameController &c)
    {
        connect(&c, &GameController::held, this, [this](const QString &n, bool d) { log << QStringLiteral("held:%1:%2").arg(n).arg(d ? 1 : 0); });
        connect(&c, &GameController::pressed, this, [this](const QString &n) { log << QStringLiteral("pressed:%1").arg(n); });
        connect(&c, &GameController::deviceRemoved, this, [this] { log << QStringLiteral("removed"); });
        connect(&c, &GameController::deviceAdded, this, [this] { log << QStringLiteral("added"); });
    }

    // Let the controller poll a few times (its own timer drives it).
    static void settle(int ms = 80) { QTest::qWait(ms); }

private Q_SLOTS:
    void initTestCase()
    {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        QVERIFY(SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD));
        // A stick already plugged in is not opened at all, so it is never
        // the first device (deviceName()) and sends nothing. One plugged
        // in later is still opened; ownDevices() leaves it out of counts.
        QStringList ignore;
        int n = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&n);
        for (int i = 0; ids && i < n; ++i) {
            if (!SDL_IsJoystickVirtual(ids[i])) {
                ignore << QStringLiteral("0x%1/0x%2")
                              .arg(SDL_GetJoystickVendorForID(ids[i]), 4, 16, QLatin1Char('0'))
                              .arg(SDL_GetJoystickProductForID(ids[i]), 4, 16, QLatin1Char('0'));
            }
        }
        SDL_free(ids);
        if (!ignore.isEmpty()) {
            qInfo("ignoring the sticks plugged in: %s", qPrintable(ignore.join(u',')));
            SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
            SDL_SetHint(SDL_HINT_JOYSTICK_BLACKLIST_DEVICES, qPrintable(ignore.join(u',')));
            QVERIFY(SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD));
            QCOMPARE(pluggedIn(), 0);
        }
    }
    void cleanupTestCase() { SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD); }
    void init() { log.clear(); }

    void defaults()
    {
        GameController c;
        QVERIFY(c.available());
        QCOMPARE(c.harpoonHoldMs(), 400);
        QCOMPARE(c.comboMs(), 800);
        QVERIFY(!c.active());
    }

    void rawDirectionsHeldAndReleased()
    {
        Virtual v(false, 2);
        QVERIFY(v.joy);
        GameController c;
        connectLog(c);
        c.setActive(true);
        QCOMPARE(ownDevices(c), 1);
        QCOMPARE(c.deviceName(), QStringLiteral("Test Stick"));
        v.axis(0, -1.0f);
        settle();
        QVERIFY(log.contains("held:left:1"));
        v.axis(0, 0);
        settle();
        QVERIFY(log.contains("held:left:0"));
        v.axis(1, 1.0f);
        settle();
        QVERIFY(log.contains("held:down:1"));
        v.axis(1, 0);
        v.hat(SDL_HAT_UP);
        settle();
        QVERIFY(log.contains("held:down:0"));
        QVERIFY(log.contains("held:up:1"));
        v.hat(SDL_HAT_CENTERED);
        settle();
        QVERIFY(log.contains("held:up:0"));
    }

    void rawDeadzone()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.axis(0, 0.3f); // a worn stick resting off centre
        v.axis(1, -0.4f);
        settle();
        log.removeAll("added");
        QVERIFY2(log.isEmpty(), qPrintable(log.join(',')));
        v.axis(0, 0.8f);
        settle();
        QVERIFY(log.contains("held:right:1"));
        v.axis(0, 0.4f); // hysteresis: still held between on and off
        settle();
        QVERIFY(!log.contains("held:right:0"));
        v.axis(0, 0.1f);
        settle();
        QVERIFY(log.contains("held:right:0"));
    }

    void rawLeftButtonIsBubbles()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.button(1, true);
        settle();
        QVERIFY(log.contains("held:fire:1"));
        v.button(1, false);
        settle();
        QVERIFY(log.contains("held:fire:0"));
        QVERIFY(!log.contains("held:harpoon:1"));
    }

    void rawRightButtonIsHarpoon()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.button(0, true);
        settle();
        QVERIFY(log.contains("held:harpoon:1"));
        QVERIFY(!log.contains("held:fire:1"));
        v.button(0, false);
        settle();
        QVERIFY(log.contains("held:harpoon:0"));
    }

    void singleButtonTapIsBubblesHoldIsHarpoon()
    {
        Virtual v(false, 1);
        GameController c;
        connectLog(c);
        c.setHarpoonHoldMs(150);
        c.setActive(true);
        // A tap: bubbles only.
        v.button(0, true);
        settle(60);
        v.button(0, false);
        settle();
        QVERIFY(log.contains("held:fire:1"));
        QVERIFY(log.contains("held:fire:0"));
        QVERIFY(!log.contains("held:harpoon:1"));
        log.clear();
        // A hold: the bubbles turn into a harpoon, and release lets go.
        v.button(0, true);
        settle(400);
        QVERIFY(log.contains("held:harpoon:1"));
        v.button(0, false);
        settle();
        QVERIFY(log.contains("held:harpoon:0"));
        QVERIFY(!log.contains("held:harpoon:1") || log.lastIndexOf("held:harpoon:0") > log.indexOf("held:harpoon:1"));
    }

    void singleButtonPauseAndHelpChords()
    {
        Virtual v(false, 1);
        GameController c;
        connectLog(c);
        c.setComboMs(150);
        c.setHarpoonHoldMs(5000);
        c.setActive(true);
        v.axis(1, 1.0f); // stick down
        v.button(0, true);
        settle(80);
        QVERIFY(!log.contains("pressed:pause")); // not yet
        settle(300);
        QCOMPARE(log.count("pressed:pause"), 1);
        settle(300);
        QCOMPARE(log.count("pressed:pause"), 1); // once, not repeating
        v.button(0, false);
        v.axis(1, 0);
        settle();
        log.clear();
        v.axis(1, -1.0f); // stick up
        v.button(0, true);
        settle(400);
        QCOMPARE(log.count("pressed:help"), 1);
        QVERIFY(!log.contains("pressed:pause"));
    }

    void twoButtonPauseChord()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setComboMs(150);
        c.setActive(true);
        v.button(0, true);
        v.button(1, true);
        settle(80);
        QVERIFY(!log.contains("pressed:pause"));
        settle(300);
        QCOMPARE(log.count("pressed:pause"), 1);
        v.button(0, false);
        v.button(1, false);
        settle();
        log.clear();
        v.axis(1, -1.0f);
        v.button(0, true);
        v.button(1, true);
        settle(400);
        QCOMPARE(log.count("pressed:help"), 1);
    }

    void rawExtraButtonsPauseAndHelp()
    {
        Virtual v(false, 12);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.button(9, true);
        settle();
        QVERIFY(log.contains("pressed:pause"));
        v.button(9, false);
        v.button(8, true);
        settle();
        QVERIFY(log.contains("pressed:help"));
    }

    void rawMenuNavigateAndChoose()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setMenu(true);
        c.setActive(true);
        v.axis(1, 1.0f);
        settle();
        QCOMPARE(log.count("pressed:down"), 1);
        v.axis(1, 0);
        settle();
        v.hat(SDL_HAT_UP);
        settle();
        QCOMPARE(log.count("pressed:up"), 1);
        v.hat(SDL_HAT_CENTERED);
        settle();
        log.clear();
        v.button(1, true);
        settle();
        QVERIFY(log.contains("pressed:choose"));
        QVERIFY(!log.contains("held:fire:1")); // menus do not fire bubbles
        v.button(1, false);
        v.button(0, true);
        settle();
        QVERIFY(log.contains("pressed:back"));
    }

    void menuRepeatsWhileHeld()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setMenu(true);
        c.setActive(true);
        v.axis(1, 1.0f);
        settle(900);
        QVERIFY2(log.count("pressed:down") >= 3, qPrintable(log.join(',')));
    }

    void stickHeldWhenMenuOpensDoesNotAct()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.axis(1, 1.0f);
        settle();
        c.setMenu(true);
        settle(600);
        QVERIFY(!log.contains("pressed:down"));
        v.axis(1, 0);
        settle();
        v.axis(1, 1.0f);
        settle();
        QCOMPARE(log.count("pressed:down"), 1);
    }

    // SDL maps the Competition Pro as a gamepad with its right button (0) as
    // SOUTH. It must still be read raw: big button 3 and small button 1
    // shoot bubbles, big button 0 throws the harpoon.
    void competitionProIsReadRaw()
    {
        Virtual v(true, 0, 0x0079, 0x181c);
        QVERIFY(SDL_IsGamepad(v.id));
        GameController c;
        connectLog(c);
        c.setActive(true);
        for (const int fire : {3, 1}) {
            log.clear();
            v.button(fire, true);
            settle();
            QVERIFY(log.contains("held:fire:1"));
            QVERIFY(!log.contains("held:harpoon:1"));
            v.button(fire, false);
            settle();
        }
        log.clear();
        v.button(0, true);
        settle();
        QVERIFY(log.contains("held:harpoon:1"));
        QVERIFY(!log.contains("held:fire:1"));
        v.button(0, false);
        settle();
        log.clear();
        v.button(4, true);
        settle();
        QVERIFY(log.contains("pressed:pause"));
        // A bouncing switch: up and down again within a poll or two is
        // still the one press, on the way down and on the way up.
        v.button(4, false);
        c.poll();
        v.button(4, true);
        c.poll();
        settle();
        v.button(4, false);
        c.poll();
        v.button(4, true);
        c.poll();
        v.button(4, false);
        c.poll();
        QCOMPARE(log.count("pressed:pause"), 1);
        // A real second press, after a steady release, counts.
        settle(300);
        v.button(4, true);
        settle();
        QCOMPARE(log.count("pressed:pause"), 2);
        v.button(4, false);
        settle();
    }

    void gamepadMapping()
    {
        Virtual v(true, 0);
        QVERIFY(v.joy);
        QVERIFY2(SDL_IsGamepad(v.id), "the virtual gamepad got no mapping");
        GameController c;
        connectLog(c);
        c.setActive(true);
        QCOMPARE(ownDevices(c), 1);
        v.axis(SDL_GAMEPAD_AXIS_LEFTX, -1.0f);
        settle();
        QVERIFY(log.contains("held:left:1"));
        v.axis(SDL_GAMEPAD_AXIS_LEFTX, 0);
        v.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, true);
        settle();
        QVERIFY(log.contains("held:left:0"));
        QVERIFY(log.contains("held:down:1"));
        v.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, false);
        log.clear();
        v.button(SDL_GAMEPAD_BUTTON_SOUTH, true);
        settle();
        QVERIFY(log.contains("held:fire:1"));
        v.button(SDL_GAMEPAD_BUTTON_SOUTH, false);
        v.button(SDL_GAMEPAD_BUTTON_EAST, true);
        settle();
        QVERIFY(log.contains("held:harpoon:1"));
        v.button(SDL_GAMEPAD_BUTTON_EAST, false);
        settle();
        log.clear();
        v.button(SDL_GAMEPAD_BUTTON_WEST, true);
        settle();
        QVERIFY(log.contains("held:harpoon:1"));
        v.button(SDL_GAMEPAD_BUTTON_WEST, false);
        v.button(SDL_GAMEPAD_BUTTON_START, true);
        settle();
        QVERIFY(log.contains("pressed:pause"));
        v.button(SDL_GAMEPAD_BUTTON_START, false);
        v.button(SDL_GAMEPAD_BUTTON_BACK, true);
        settle();
        QVERIFY(log.contains("pressed:help"));
    }

    void gamepadMenu()
    {
        Virtual v(true, 0);
        GameController c;
        connectLog(c);
        c.setMenu(true);
        c.setActive(true);
        v.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, true);
        settle();
        QCOMPARE(log.count("pressed:down"), 1);
        v.button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, false);
        v.button(SDL_GAMEPAD_BUTTON_SOUTH, true);
        settle();
        QVERIFY(log.contains("pressed:choose"));
        v.button(SDL_GAMEPAD_BUTTON_SOUTH, false);
        v.button(SDL_GAMEPAD_BUTTON_EAST, true);
        settle();
        QVERIFY(log.contains("pressed:back"));
    }

    void hotplugRemoveEmitsDeviceRemoved()
    {
        auto v = std::make_unique<Virtual>(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        QCOMPARE(ownDevices(c), 1);
        v->button(1, true); // fire (left) held when it is pulled out
        settle();
        log.clear();
        v->detach();
        settle();
        QVERIFY(log.contains("removed"));
        QCOMPARE(ownDevices(c), 0);
        QVERIFY(log.contains("held:fire:0")); // nothing is left held
    }

    void hotplugAddMidGame()
    {
        GameController c;
        connectLog(c);
        c.setActive(true);
        QCOMPARE(ownDevices(c), 0);
        Virtual v(false, 2);
        settle();
        QVERIFY(log.contains("added"));
        QCOMPARE(ownDevices(c), 1);
        v.axis(0, 1.0f);
        settle();
        QVERIFY(log.contains("held:right:1"));
    }

    void deactivatingReleasesEverything()
    {
        Virtual v(false, 2);
        GameController c;
        connectLog(c);
        c.setActive(true);
        v.axis(0, 1.0f);
        v.button(1, true); // fire (left)
        settle();
        log.clear();
        c.setActive(false);
        QVERIFY(log.contains("held:right:0"));
        QVERIFY(log.contains("held:fire:0"));
        QCOMPARE(ownDevices(c), 0);
    }
};

QTEST_GUILESS_MAIN(GameControllerTest)
#include "game_controller_test.moc"
