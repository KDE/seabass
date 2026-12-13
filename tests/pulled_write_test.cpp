// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Issue #287: what a pulled stick was being written for is latched per
// library at the pull. A write on stick A says nothing about stick B; a
// finished write, a returned stick and a dismissed notice all clear it.

#include <QCoreApplication>
#include <QString>

#include <cstdlib>
#include <filesystem>
#include <iostream>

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

    // A direct write on A fails with the stick gone: A is latched, B is not.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->onStickRemoved(b, QStringLiteral("B"));
    CHECK(r->pulledWriteFor(b).isEmpty());
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->pulledWriteFor(a) == QLatin1String("direct"));
    CHECK(r->pulledWriteFor(b).isEmpty());
    // The write failing afterwards does not forget it.
    r->leaveDirectWrite(a);
    CHECK(r->pulledWriteFor(a) == QLatin1String("direct"));
    // Back: cleared.
    r->onStickReturned(a, QStringLiteral("hardware"), QString());
    CHECK(r->pulledWriteFor(a).isEmpty());

    // A write that finished before the pull leaves nothing to say.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->leaveDirectWrite(a);
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->pulledWriteFor(a).isEmpty());

    // A stale latch is replaced by the next pull's truth, and dismissed.
    CHECK(!r->enterDirectWrite(a, QStringLiteral("A")).has_value());
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->pulledWriteFor(a) == QLatin1String("direct"));
    r->leaveDirectWrite(a);
    r->onStickRemoved(a, QStringLiteral("A"));
    CHECK(r->pulledWriteFor(a).isEmpty());

    return failures == 0 ? 0 : 1;
}
