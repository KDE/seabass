// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #287: what a pulled stick was being written for is latched per
// library at the pull. A write on stick A says nothing about stick B; a
// finished write, a returned stick and a dismissed notice all clear it.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QString>

#include <cstdlib>
#include <filesystem>
#include <iostream>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            std::cerr << "FAILED line " << __LINE__ << ": " #cond "\n"; \
            ++failures; \
        } \
    } while (0)

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    const fs::path home = seabass::testing::scratchRoot() / "pulled_write";
    fs::remove_all(home);
    fs::create_directories(home);
    qputenv("SEABASS_HOME", QByteArray::fromStdString(seabass::pathToUtf8(home)));
    QCoreApplication app(argc, argv);
    EditSessionRegistry *r = EditSessionRegistry::instance();
    const QString a = QStringLiteral("stick-a");
    const QString b = QStringLiteral("stick-b");

    r->setWriteSettleMs(150);
    const auto settle = [] {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < 400) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
    };

    // The order the app has: the write starts, the stick list's counts
    // change (the page's dialog opens and asks) BEFORE stickRemoved comes.
    // The answer is already there, for A only.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    CHECK(r->writeWhenPulled(b).isEmpty());

    // The write fails in milliseconds and lets go before stickRemoved
    // (a 500 ms debounce later): still latched, and stickRemoved changes
    // nothing.
    r->leaveDirectWrite(a);
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    r->onStickRemoved(a, QStringLiteral("A"));
    r->onStickRemoved(b, QStringLiteral("B"));
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    CHECK(r->writeWhenPulled(b).isEmpty());
    // Back: cleared.
    r->onStickReturned(a, QStringLiteral("hardware"), QString());
    CHECK(r->writeWhenPulled(a).isEmpty());

    // A write that finished, the stick staying: forgotten after the settle time.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->leaveDirectWrite(a);
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    settle();
    CHECK(r->writeWhenPulled(a).isEmpty());

    // A write that succeeded, then a pull straight away ("Done, pull the
    // stick"): nothing to warn about, no waiting for the settle time.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->leaveDirectWrite(a, true);
    CHECK(r->writeWhenPulled(a).isEmpty());
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->writeWhenPulled(a).isEmpty());
    r->onStickReturned(a, QStringLiteral("hardware"), QString());

    // Two writes beside each other, one failed, the other succeeded
    // last: the failure is not forgotten.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->leaveDirectWrite(a, false);
    r->leaveDirectWrite(a, true);
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    r->dismissPulledWrite(a);
    // The failure flag resets with the next write: a clean one right
    // after clears at once, no settle time.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->leaveDirectWrite(a, true);
    CHECK(r->writeWhenPulled(a).isEmpty());

    // Dismissed by the page.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
    r->dismissPulledWrite(a);
    CHECK(r->writeWhenPulled(a).isEmpty());
    r->leaveDirectWrite(a);

    // A hold that only reads the stick (a backup: the archive goes to the
    // host) latches nothing, and still keeps other writers out.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A"), EditSessionRegistry::HoldKind::Exclusive, false).has_value());
    CHECK(r->writeWhenPulled(a).isEmpty());
    CHECK(r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->writeWhenPulled(a).isEmpty());
    r->leaveDirectWrite(a, true);
    r->onStickReturned(a, QStringLiteral("hardware"), QString());
    CHECK(r->writeWhenPulled(a).isEmpty());

    // The hold object, as a controller uses it: release(true) on a clean
    // finish clears at once, plain release() leaves it for the settle time.
    {
        seabass::gui::DirectWriteHold hold;
        CHECK(!hold.acquire({a}, QStringLiteral("A")).has_value());
        CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
        hold.release(true);
        CHECK(r->writeWhenPulled(a).isEmpty());
        CHECK(!hold.acquire({a}, QStringLiteral("A")).has_value());
        hold.release();
        CHECK(r->writeWhenPulled(a) == QLatin1String("direct"));
        r->dismissPulledWrite(a);
        seabass::gui::DirectWriteHold backup;
        CHECK(!backup.acquire({a}, QStringLiteral("A"), {}, {}, {}, seabass::gui::DirectWriteHold::Kind::Exclusive, {a})
                   .has_value());
        CHECK(r->writeWhenPulled(a).isEmpty());
        backup.release();

        // Per id: a clone reads its source and writes its target, so only
        // the target latches.
        seabass::gui::DirectWriteHold clone;
        CHECK(!clone.acquire({a, b}, QStringLiteral("A"), {}, {}, {}, seabass::gui::DirectWriteHold::Kind::Exclusive, {a})
                   .has_value());
        CHECK(r->writeWhenPulled(a).isEmpty());
        CHECK(r->writeWhenPulled(b) == QLatin1String("direct"));
        clone.release(true);
        CHECK(r->writeWhenPulled(b).isEmpty());

        // A refusal on the second id: nothing ran, so the first leaves no
        // mark behind either.
        CHECK(!r->enterDirectWrite(b, QStringLiteral("B")).has_value());
        seabass::gui::DirectWriteHold refused;
        const auto refusal = refused.acquire({a, b}, QStringLiteral("A"), {}, {}, {},
                                             seabass::gui::DirectWriteHold::Kind::Exclusive);
        CHECK(refusal.has_value());
        CHECK(!refused.held());
        CHECK(r->writeWhenPulled(a).isEmpty());
        r->leaveDirectWrite(b, true);
    }

    return failures == 0 ? 0 : 1;
}
