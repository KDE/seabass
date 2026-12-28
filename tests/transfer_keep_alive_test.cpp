// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The once-a-second look at a transfer that has gone quiet (#565), with a
// short interval so the test is quick.

#include "gui/transfer_keep_alive.hpp"

#include <QtTest>

using seabass::gui::TransferKeepAlive;

class TransferKeepAliveTest : public QObject
{
    Q_OBJECT
private slots:
    void tickRepeatsWithTheLastNumbers()
    {
        int ticks = 0;
        qint64 seenLeft = -1;
        TransferKeepAlive *self = nullptr;
        TransferKeepAlive keepAlive(
            [&]() {
                ++ticks;
                seenLeft = self->last().bytesLeft;
            },
            10);
        self = &keepAlive;
        QVERIFY(!keepAlive.active());
        keepAlive.feed({100, 900, 1, 9});
        QVERIFY(keepAlive.active());
        keepAlive.feed({200, 800, 2, 8});  // the latest numbers win, the timer is not restarted
        QTRY_VERIFY_WITH_TIMEOUT(ticks >= 3, 2000);
        QCOMPARE(seenLeft, qint64(800));
        QCOMPARE(keepAlive.last().filesDone, qint64(2));
    }

    void stopEndsTheTicks()
    {
        int ticks = 0;
        TransferKeepAlive keepAlive([&]() { ++ticks; }, 10);
        keepAlive.feed({1, 1, 0, 0});
        QTRY_VERIFY_WITH_TIMEOUT(ticks >= 1, 2000);
        keepAlive.stop();
        QVERIFY(!keepAlive.active());
        const int after = ticks;
        QTest::qWait(60);
        QCOMPARE(ticks, after);
        keepAlive.feed({2, 1, 0, 0});  // a new transfer starts it again
        QTRY_VERIFY_WITH_TIMEOUT(ticks > after, 2000);
    }
};

QTEST_GUILESS_MAIN(TransferKeepAliveTest)
#include "transfer_keep_alive_test.moc"
