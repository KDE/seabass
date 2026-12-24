// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "game_controller.hpp"

#include <QByteArray>
#include <QElapsedTimer>
#include <QList>
#include <QTimer>
#include <QtGlobal>

#include <algorithm>
#include <array>
#include <cmath>

#ifdef SEABASS_HAVE_SDL3
#include <SDL3/SDL.h>
#endif

namespace seabass::gui::game
{

namespace
{

// What a device can say, whatever its layout. Everything a device reports
// is first reduced to these eight levels; the rest of the file never sees
// a button number again.
enum Input
{
    Left,
    Right,
    Up,
    Down,
    Fire,    // play: bubbles.   menu: choose
    Harpoon, // play: harpoon.   menu: back
    Pause,
    Help,
    InputCount
};
using Inputs = std::array<bool, InputCount>;

// ---------------------------------------------------------------------
// THE MAPPING TABLES. Correct a stick here and nowhere else.
// ---------------------------------------------------------------------

// Raw joystick (SDL_IsGamepad false): buttons by number.
struct RawButton
{
    int button;
    Input input;
};
// The Competition Pro's two big fire buttons are 3 (bubbles) and 0
// (harpoon); its small buttons are 1 on the right and 4 on the left
// (logged on the real stick). 1 also shoots bubbles, so a plain two-button
// stick gets bubbles and harpoon; 4 pauses.
// A stick with one button uses kRawSingleFire instead.
// Sticks SDL knows as a gamepad whose layout puts our buttons the wrong way
// round. The Competition Pro (0079:181c) is mapped as an Android gamepad
// with its right button as SOUTH, so it would fire bubbles on the right.
// These are opened as raw joysticks and go through kRawButtons instead.
#ifdef SEABASS_HAVE_SDL3
struct UsbId {
    Uint16 vendor;
    Uint16 product;
};
constexpr UsbId kOpenRaw[] = {
    {0x0079, 0x181c}, // Speedlink Competition Pro
};

bool opensRaw(SDL_JoystickID id)
{
    const Uint16 vendor = SDL_GetJoystickVendorForID(id);
    const Uint16 product = SDL_GetJoystickProductForID(id);
    for (const UsbId &u : kOpenRaw)
        if (u.vendor == vendor && u.product == product)
            return true;
    return false;
}

// The tests' switch (see game_controller.hpp): unset, every stick is opened;
// set, only SDL's virtual sticks are, and with "virtual-counts-as-real" not
// even those.
bool mayOpen(SDL_JoystickID id)
{
    const QByteArray mode = qgetenv("SEABASS_TEST_JOYSTICKS");
    if (mode.isEmpty())
        return true;
    const bool real = !SDL_IsJoystickVirtual(id) || mode == "virtual-counts-as-real";
    return !real;
}
#endif

constexpr RawButton kRawButtons[] = {
    {3, Fire},    // Competition Pro: big button
    {1, Fire},    // Competition Pro: small right button
    {0, Harpoon}, // Competition Pro: other big button
    {4, Pause},   // Competition Pro: small left button
    {8, Help},    // only on a stick that really has them
    {9, Pause},
};
// Raw joystick: the stick is axis 0 (x) and 1 (y), and the first hat.
constexpr int kRawAxisX = 0;
constexpr int kRawAxisY = 1;
// A stick with fewer buttons than this has one fire button and uses the
// hold-for-harpoon trick; it also has no room for dedicated pause / help.
constexpr int kRawMinButtonsForTwoFire = 2;
constexpr int kRawSingleFire = 0; // the only button of a one-button stick

constexpr float kAxisOn = 0.5f;  // beyond this a direction starts
constexpr float kAxisOff = 0.35f; // and it ends only below this

// Menu key repeat.
constexpr qint64 kRepeatFirstMs = 400;
constexpr qint64 kRepeatNextMs = 120;

constexpr int kPollIntervalMs = 16;

// Pause and help count a press only once the button has been up this long
// since its last release. A cheap stick's switch bounces: one push reads
// as press, release, press a poll or two apart, and pause would pause and
// resume at once.
constexpr qint64 kRearmMs = 120;

const char *const kHeldNames[] = {"left", "right", "up", "down", "fire", "harpoon"};

} // namespace

struct GameController::Impl
{
    explicit Impl(GameController *owner)
        : q(owner)
    {
        clock.start();
        timer.setInterval(kPollIntervalMs);
        timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, q, [this] { q->poll(); });
    }

    GameController *q;
    QTimer timer;
    QElapsedTimer clock;
    bool active = false;
    bool menu = false;
    int harpoonHoldMs = 400;
    int comboMs = 800;

    // Aggregated levels of the previous poll and what was routed.
    Inputs prev{};
    // A fire / harpoon press that went out as `held` (play mode); its
    // release must go out as `held` too, whatever the mode is by then.
    std::array<bool, InputCount> routedAsHeld{};
    // Menu navigation: armed when the direction was released since the
    // last time it counted, so a stick still pushed when a menu opens
    // does not act until it comes back.
    std::array<bool, InputCount> armed{{true, true, true, true}};
    std::array<qint64, InputCount> nextRepeat{};
    // When pause / help last went up, for kRearmMs (-1: never).
    qint64 pauseReleasedAt = -1;
    qint64 helpReleasedAt = -1;

    // Per-device single-button and combo state, kept next to the device.
    struct Timing
    {
        qint64 fireSince = -1;
        bool harpoonByHold = false;
        qint64 pauseSince = -1;
        qint64 helpSince = -1;
        bool pauseDone = false;
        bool helpDone = false;
        std::array<bool, 4> dir{};
    };

#ifdef SEABASS_HAVE_SDL3
    struct Device
    {
        SDL_JoystickID id = 0;
        SDL_Gamepad *pad = nullptr;
        SDL_Joystick *joy = nullptr;
        QString name;
        Timing t;
    };
    QList<Device> devices;
    bool sdlUp = false;

    static float axis(Sint16 v) { return float(v) / 32767.f; }

    static void applyAxis(float v, std::array<bool, 4> &dir, Input neg, Input pos, Inputs &out)
    {
        // `dir` carries the hysteresis for this axis's two directions.
        const int n = neg == Left ? 0 : 2;
        const int p = n + 1;
        dir[n] = v <= -(dir[n] ? kAxisOff : kAxisOn);
        dir[p] = v >= (dir[p] ? kAxisOff : kAxisOn);
        out[neg] = out[neg] || dir[n];
        out[pos] = out[pos] || dir[p];
    }

    void openDevice(SDL_JoystickID id)
    {
        for (const Device &d : devices)
            if (d.id == id)
                return;
        if (!mayOpen(id))
            return;
        Device d;
        d.id = id;
        if (SDL_IsGamepad(id) && !opensRaw(id)) {
            d.pad = SDL_OpenGamepad(id);
            if (!d.pad)
                return;
            d.name = QString::fromUtf8(SDL_GetGamepadName(d.pad));
        } else {
            d.joy = SDL_OpenJoystick(id);
            if (!d.joy)
                return;
            d.name = QString::fromUtf8(SDL_GetJoystickName(d.joy));
        }
        devices.append(d);
        Q_EMIT q->devicesChanged();
        Q_EMIT q->deviceAdded();
    }

    bool closeDevice(SDL_JoystickID id)
    {
        for (int i = 0; i < devices.size(); ++i) {
            if (devices[i].id != id)
                continue;
            if (devices[i].pad)
                SDL_CloseGamepad(devices[i].pad);
            if (devices[i].joy)
                SDL_CloseJoystick(devices[i].joy);
            devices.removeAt(i);
            return true;
        }
        return false;
    }

    void closeAll()
    {
        while (!devices.isEmpty())
            closeDevice(devices.first().id);
    }

    // One device reduced to the eight levels.
    Inputs read(Device &d, qint64 now)
    {
        Inputs in{};
        if (d.pad) {
            auto btn = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(d.pad, b); };
            in[Left] = btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
            in[Right] = btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
            in[Up] = btn(SDL_GAMEPAD_BUTTON_DPAD_UP);
            in[Down] = btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
            applyAxis(axis(SDL_GetGamepadAxis(d.pad, SDL_GAMEPAD_AXIS_LEFTX)), d.t.dir, Left, Right, in);
            applyAxis(axis(SDL_GetGamepadAxis(d.pad, SDL_GAMEPAD_AXIS_LEFTY)), d.t.dir, Up, Down, in);
            in[Fire] = btn(SDL_GAMEPAD_BUTTON_SOUTH);
            in[Harpoon] = btn(SDL_GAMEPAD_BUTTON_EAST) || btn(SDL_GAMEPAD_BUTTON_WEST);
            in[Pause] = btn(SDL_GAMEPAD_BUTTON_START);
            in[Help] = btn(SDL_GAMEPAD_BUTTON_BACK);
            return in;
        }

        SDL_Joystick *j = d.joy;
        if (SDL_GetNumJoystickAxes(j) > kRawAxisX)
            applyAxis(axis(SDL_GetJoystickAxis(j, kRawAxisX)), d.t.dir, Left, Right, in);
        if (SDL_GetNumJoystickAxes(j) > kRawAxisY)
            applyAxis(axis(SDL_GetJoystickAxis(j, kRawAxisY)), d.t.dir, Up, Down, in);
        if (SDL_GetNumJoystickHats(j) > 0) {
            const Uint8 hat = SDL_GetJoystickHat(j, 0);
            in[Left] = in[Left] || (hat & SDL_HAT_LEFT);
            in[Right] = in[Right] || (hat & SDL_HAT_RIGHT);
            in[Up] = in[Up] || (hat & SDL_HAT_UP);
            in[Down] = in[Down] || (hat & SDL_HAT_DOWN);
        }
        const int buttons = SDL_GetNumJoystickButtons(j);
        const bool oneButton = buttons < kRawMinButtonsForTwoFire;
        if (oneButton) {
            if (buttons > kRawSingleFire && SDL_GetJoystickButton(j, kRawSingleFire))
                in[Fire] = true;
        } else {
            for (const RawButton &b : kRawButtons)
                if (b.button < buttons && SDL_GetJoystickButton(j, b.button))
                    in[b.input] = true;
        }

        // Few buttons: pause and help are chords, and one button also
        // throws harpoons by being held.
        const bool fire = in[Fire];
        const bool harp = in[Harpoon];
        const bool up = in[Up];
        const bool down = in[Down];
        bool wantPause = false;
        bool wantHelp = false;
        if (oneButton) {
            wantPause = fire && down;
            wantHelp = fire && up;
            if (!fire) {
                d.t.fireSince = -1;
                d.t.harpoonByHold = false;
            } else if (up || down) {
                d.t.fireSince = now; // a chord, not a harpoon
            } else {
                if (d.t.fireSince < 0)
                    d.t.fireSince = now;
                if (now - d.t.fireSince >= harpoonHoldMs)
                    d.t.harpoonByHold = true;
            }
            if (d.t.harpoonByHold) {
                in[Fire] = false;
                in[Harpoon] = true;
            }
        } else if (buttons < 10) {
            // Two fire buttons and nothing spare: both together.
            wantPause = fire && harp && !up;
            wantHelp = fire && harp && up;
        }
        auto chord = [&](bool want, qint64 &since, bool &done) {
            if (!want) {
                since = -1;
                done = false;
                return false;
            }
            if (since < 0)
                since = now;
            if (!done && now - since >= comboMs) {
                done = true;
                return true; // one poll only
            }
            return false;
        };
        if (chord(wantPause, d.t.pauseSince, d.t.pauseDone))
            in[Pause] = true;
        if (chord(wantHelp, d.t.helpSince, d.t.helpDone))
            in[Help] = true;
        return in;
    }

    void pumpEvents(bool &removed)
    {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_JOYSTICK_ADDED) {
                openDevice(e.jdevice.which);
            } else if (e.type == SDL_EVENT_JOYSTICK_REMOVED) {
                // Gamepads raise the joystick event too, so this one
                // event is the whole hotplug story for both kinds.
                if (closeDevice(e.jdevice.which)) {
                    removed = true;
                    Q_EMIT q->devicesChanged();
                }
            }
        }
    }

    void startSdl()
    {
        if (sdlUp)
            return;
        // A game window is not an SDL window; without this SDL drops
        // joystick events for want of focus on one of its own.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        // SDL would otherwise catch SIGINT and SIGTERM for the whole process
        // and turn them into a quit event nobody reads: Seabass could then
        // not be ended by a signal, nor by a logout, while the game is open.
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) {
            qWarning("Game controllers: SDL could not start: %s", SDL_GetError());
            return;
        }
        sdlUp = true;
        int n = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&n);
        for (int i = 0; i < n; ++i)
            openDevice(ids[i]);
        SDL_free(ids);
    }

    void stopSdl()
    {
        if (!sdlUp)
            return;
        closeAll();
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD);
        sdlUp = false;
        Q_EMIT q->devicesChanged();
    }
#endif

    // Aggregated levels in, signals out.
    void process(const Inputs &now, qint64 nowMs)
    {
        for (int i = Left; i <= Harpoon; ++i) {
            const bool down = now[i];
            const bool was = prev[i];
            if (i >= Fire) {
                if (down && !was) {
                    if (menu) {
                        Q_EMIT q->pressed(i == Fire ? QStringLiteral("choose") : QStringLiteral("back"));
                        routedAsHeld[i] = false;
                    } else {
                        routedAsHeld[i] = true;
                        Q_EMIT q->held(QLatin1String(kHeldNames[i]), true);
                    }
                } else if (!down && was && routedAsHeld[i]) {
                    routedAsHeld[i] = false;
                    Q_EMIT q->held(QLatin1String(kHeldNames[i]), false);
                }
                continue;
            }
            if (down != was)
                Q_EMIT q->held(QLatin1String(kHeldNames[i]), down);
            if (!down) {
                armed[i] = true;
            } else if (menu && armed[i]) {
                if (!was) {
                    Q_EMIT q->pressed(QLatin1String(kHeldNames[i]));
                    nextRepeat[i] = nowMs + kRepeatFirstMs;
                } else if (nowMs >= nextRepeat[i]) {
                    Q_EMIT q->pressed(QLatin1String(kHeldNames[i]));
                    nextRepeat[i] = nowMs + kRepeatNextMs;
                }
            }
        }
        auto steadyPress = [&](Input i, qint64 &releasedAt) {
            const bool press = now[i] && !prev[i] && (releasedAt < 0 || nowMs - releasedAt >= kRearmMs);
            if (!now[i] && prev[i])
                releasedAt = nowMs;
            return press;
        };
        if (steadyPress(Pause, pauseReleasedAt))
            Q_EMIT q->pressed(QStringLiteral("pause"));
        if (steadyPress(Help, helpReleasedAt))
            Q_EMIT q->pressed(QStringLiteral("help"));
        prev = now;
    }

    // Let everything go: the game must not be left with a held key.
    void releaseAll()
    {
        Inputs none{};
        process(none, clock.elapsed());
    }
};

GameController::GameController(QObject *parent)
    : QObject(parent)
    , d(std::make_unique<Impl>(this))
{
}

GameController::~GameController()
{
#ifdef SEABASS_HAVE_SDL3
    d->timer.stop();
    d->stopSdl();
#endif
}

bool GameController::active() const
{
    return d->active;
}

void GameController::setActive(bool active)
{
    if (d->active == active)
        return;
    d->active = active;
#ifdef SEABASS_HAVE_SDL3
    if (active) {
        d->startSdl();
        d->timer.start();
    } else {
        d->timer.stop();
        d->releaseAll();
        d->stopSdl();
    }
#endif
    Q_EMIT activeChanged();
}

bool GameController::menu() const
{
    return d->menu;
}

void GameController::setMenu(bool menu)
{
    if (d->menu == menu)
        return;
    d->menu = menu;
    if (menu) {
        // A direction already pushed does not act until it comes back.
        for (int i = Left; i <= Down; ++i)
            if (d->prev[i])
                d->armed[i] = false;
    }
    Q_EMIT menuChanged();
}

bool GameController::available() const
{
#ifdef SEABASS_HAVE_SDL3
    return true;
#else
    return false;
#endif
}

int GameController::deviceCount() const
{
#ifdef SEABASS_HAVE_SDL3
    return int(d->devices.size());
#else
    return 0;
#endif
}

QString GameController::deviceName() const
{
#ifdef SEABASS_HAVE_SDL3
    return d->devices.isEmpty() ? QString() : d->devices.first().name;
#else
    return {};
#endif
}

int GameController::harpoonHoldMs() const
{
    return d->harpoonHoldMs;
}

void GameController::setHarpoonHoldMs(int ms)
{
    if (ms < 0 || d->harpoonHoldMs == ms)
        return;
    d->harpoonHoldMs = ms;
    Q_EMIT timingsChanged();
}

int GameController::comboMs() const
{
    return d->comboMs;
}

void GameController::setComboMs(int ms)
{
    if (ms < 0 || d->comboMs == ms)
        return;
    d->comboMs = ms;
    Q_EMIT timingsChanged();
}

void GameController::poll()
{
#ifdef SEABASS_HAVE_SDL3
    if (!d->active || !d->sdlUp)
        return;
    bool removed = false;
    d->pumpEvents(removed);
    const qint64 now = d->clock.elapsed();
    Inputs all{};
    for (auto &dev : d->devices) {
        const Inputs in = d->read(dev, now);
        for (int i = 0; i < InputCount; ++i)
            all[i] = all[i] || in[i];
    }
    d->process(all, now);
    if (removed)
        Q_EMIT deviceRemoved();
#endif
}

} // namespace seabass::gui::game
