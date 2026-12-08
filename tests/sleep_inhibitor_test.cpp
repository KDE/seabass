// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// SleepInhibitor: one system inhibitor however many operations overlap,
// let go with the last of them -- and the real one: on Linux, listed by
// systemd-inhibit while it is held; on Windows, granted by the system and,
// from an elevated prompt, listed by powercfg /requests.
//
// Over SSH logind denies the inhibitor (polkit: not a local session). Only
// that refusal, and only there, is said and passed over. With
// SEABASS_SLEEP_INHIBITOR_STRICT=1 nothing is: the release rig sets it.
// SEABASS_SLEEP_INHIBITOR_TEST_REFUSE=<D-Bus error name> stands in for
// logind with a refusal, to see what the test makes of it.

#include <QCoreApplication>
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusVariant>
#endif
#include <QProcess>
#include <QStandardPaths>
#include <QString>

#include <cassert>
#include <iostream>
#include <memory>
#include <optional>

#include "gui/sleep_inhibitor.hpp"

using seabass::gui::SleepInhibitor;

namespace
{

struct Counts
{
    int acquires = 0;
    int releases = 0;
    bool held = false;
    bool refuse = false;
    QString why;
};

class FakeSleep : public SleepInhibitor::Backend
{
public:
    explicit FakeSleep(std::shared_ptr<Counts> counts) : m_counts(std::move(counts)) {}
    bool acquire(const QString &why) override
    {
        ++m_counts->acquires;
        if (m_counts->refuse) {
            return false;
        }
        m_counts->held = true;
        m_counts->why = why;
        return true;
    }
    void release() override
    {
        ++m_counts->releases;
        m_counts->held = false;
    }

private:
    std::shared_ptr<Counts> m_counts;
};

#ifdef Q_OS_LINUX
// systemd-inhibit's own list, or nullopt when there is no logind to ask.
std::optional<QString> inhibitorList()
{
    if (QStandardPaths::findExecutable(QStringLiteral("systemd-inhibit")).isEmpty()) {
        return std::nullopt;
    }
    QProcess list;
    list.start(QStringLiteral("systemd-inhibit"), {QStringLiteral("--list"), QStringLiteral("--no-pager")});
    if (!list.waitForFinished(5000) || list.exitStatus() != QProcess::NormalExit || list.exitCode() != 0) {
        return std::nullopt;
    }
    return QString::fromUtf8(list.readAllStandardOutput());
}

const QString AccessDenied = QStringLiteral("org.freedesktop.DBus.Error.AccessDenied");

// Whether this process belongs to a remote logind session. One of no
// session (a service of the user's) is local.
bool overSsh()
{
    const bool sshEnvironment = qEnvironmentVariableIsSet("SSH_CONNECTION");
    const QString login1 = QStringLiteral("org.freedesktop.login1");
    QDBusConnection bus = QDBusConnection::systemBus();
    QDBusMessage find = QDBusMessage::createMethodCall(login1, QStringLiteral("/org/freedesktop/login1"),
                                                       login1 + QStringLiteral(".Manager"),
                                                       QStringLiteral("GetSessionByPID"));
    find << static_cast<uint>(QCoreApplication::applicationPid());
    const QDBusReply<QDBusObjectPath> session = bus.call(find, QDBus::Block, 3000);
    if (!session.isValid()) {
        return session.error().name() != login1 + QStringLiteral(".NoSessionForPID") && sshEnvironment;
    }
    QDBusMessage get = QDBusMessage::createMethodCall(login1, session.value().path(),
                                                      QStringLiteral("org.freedesktop.DBus.Properties"),
                                                      QStringLiteral("Get"));
    get << login1 + QStringLiteral(".Session") << QStringLiteral("Remote");
    const QDBusReply<QDBusVariant> remote = bus.call(get, QDBus::Block, 3000);
    return remote.isValid() ? remote.value().variant().toBool() : sshEnvironment;
}

// Whether a refusal with this warning is the one to pass over.
bool passedOver(const QString &warning, bool ssh, bool strict)
{
    return ssh && !strict && warning.endsWith(QLatin1Char('(') + AccessDenied + QLatin1Char(')'));
}

// What the backend last warned of, printed as well.
QString lastWarning;
void keepWarning(QtMsgType, const QMessageLogContext &, const QString &message)
{
    lastWarning = message;
    std::cerr << message.toStdString() << std::endl;
}

class RefusingLogind : public SleepInhibitor::Backend
{
public:
    explicit RefusingLogind(QString error) : m_error(std::move(error)) {}
    bool acquire(const QString &) override
    {
        qWarning("seabass: cannot keep the system awake: refused (%s)", qPrintable(m_error));
        return false;
    }
    void release() override {}

private:
    QString m_error;
};
#endif

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

#ifdef Q_OS_LINUX
    // Case 1, before any fake replaces it: the real backend, where logind
    // is there to ask. Skipped without one (containers, CI), unless strict.
    {
        const QString denied = QStringLiteral("seabass: cannot keep the system awake: Access denied (%1)").arg(AccessDenied);
        assert(passedOver(denied, true, false));
        assert(!passedOver(denied, false, false) && "a refusal in a local session fails");
        assert(!passedOver(denied, true, true) && "strict: fails over SSH too");
        assert(!passedOver(QStringLiteral("... (org.freedesktop.DBus.Error.NoReply)"), true, false)
               && !passedOver(QString(), true, false) && "any other error fails");

        const bool strict = qEnvironmentVariableIntValue("SEABASS_SLEEP_INHIBITOR_STRICT") != 0;
        if (const QString error = qEnvironmentVariable("SEABASS_SLEEP_INHIBITOR_TEST_REFUSE"); !error.isEmpty()) {
            SleepInhibitor::setBackendForTesting(std::make_unique<RefusingLogind>(error));
        }
        const auto before = inhibitorList();
        const QString why = QStringLiteral("sleep_inhibitor_test %1").arg(QCoreApplication::applicationPid());
        if (!before) {
            assert(!strict && "strict, and no logind to ask");
            std::cout << "case 1 skipped: no logind to ask (systemd-inhibit --list unavailable)\n";
        } else {
            assert(!before->contains(why));
            bool granted = false;
            {
                const QtMessageHandler handler = qInstallMessageHandler(keepWarning);
                auto token = SleepInhibitor::hold(why);
                qInstallMessageHandler(handler);
                granted = SleepInhibitor::granted();
                assert((granted || passedOver(lastWarning, overSsh(), strict)) && "logind must grant the inhibitor");
                const auto during = inhibitorList();
                assert(during && during->contains(why) == granted
                       && "logind must list the inhibitor while it is held");
            }
            const auto after = inhibitorList();
            assert(after && !after->contains(why) && "and drop it once the last hold is gone");
            if (granted) {
                std::cout << "case 1 (logind lists the inhibitor while held, and drops it after) OK\n";
            } else {
                std::cout << "case 1 NOT CHECKED: over SSH logind denies the inhibitor; run this test in a local "
                             "session to check it\n";
            }
        }
    }
#endif

#ifdef Q_OS_WIN
    // Case 1w, before any fake replaces it: the real power request. That
    // Windows grants it is checked everywhere; that powercfg /requests lists
    // it needs an elevated prompt, and is skipped without one (and under
    // Wine, which has no powercfg).
    {
        const QString why = QStringLiteral("sleep_inhibitor_test %1").arg(QCoreApplication::applicationPid());
        {
            auto token = SleepInhibitor::hold(why);
            assert(SleepInhibitor::granted() && "Windows must grant the power request");
            QProcess requests;
            requests.start(QStringLiteral("powercfg"), {QStringLiteral("/requests")});
            const bool finished = requests.waitForFinished(10000) && requests.exitStatus() == QProcess::NormalExit;
            const QString listed = finished ? QString::fromLocal8Bit(requests.readAllStandardOutput()) : QString();  // narrow-ok: powercfg console output, not a path
            // Gated on the listing itself, not the exit code: a prompt without
            // the rights to list requests may still exit 0 with a message.
            // A real listing always has its SYSTEM: section.
            if (listed.contains(QStringLiteral("SYSTEM:"))) {
                assert(listed.contains(why) && "powercfg /requests must list the request while it is held");
                std::cout << "case 1w: powercfg /requests lists the request while it is held\n";
            } else {
                std::cout << "case 1w: powercfg /requests not available here (needs an elevated prompt), "
                             "listing not checked\n";
            }
        }
        assert(!SleepInhibitor::granted());
        std::cout << "case 1w (Windows grants the power request, and it is let go after) OK\n";
    }
#endif

    auto counts = std::make_shared<Counts>();
    SleepInhibitor::setBackendForTesting(std::make_unique<FakeSleep>(counts));

    // Case 2: overlapping holds share one system inhibitor, named after the
    // first, and let it go with the last.
    {
        auto first = SleepInhibitor::hold(QStringLiteral("Backing up a USB stick"));
        auto second = SleepInhibitor::hold(QStringLiteral("Formatting a USB stick"));
        assert(counts->acquires == 1 && counts->held);
        assert(SleepInhibitor::granted());
        assert(counts->why == QStringLiteral("Backing up a USB stick"));
        assert(SleepInhibitor::activeHolds() == 2);
        first.reset();
        assert(counts->held && counts->releases == 0 && "one operation finishing must not wake the other's guard");
        second.reset();
        assert(!counts->held && counts->releases == 1);
        assert(!SleepInhibitor::granted() && "nothing is granted with nothing held");
        assert(SleepInhibitor::activeHolds() == 0);
        std::cout << "case 2 (overlapping holds share one inhibitor) OK\n";
    }

    // Case 3: a token copied into a task keeps the hold until the last copy
    // goes -- the way a QtConcurrent lambda carries it.
    {
        auto token = SleepInhibitor::hold(QStringLiteral("Saving changes to a DJ library"));
        auto copy = token;
        token.reset();
        assert(counts->held && "a copy of the token still holds");
        copy.reset();
        assert(!counts->held);
        std::cout << "case 3 (a copied token holds until the last copy goes) OK\n";
    }

    // Case 4: a system that refuses costs nothing: the token still works,
    // nothing is released that was never taken, and the next operation
    // after everything let go asks again.
    {
        counts->refuse = true;
        const int acquiresBefore = counts->acquires;
        const int releasesBefore = counts->releases;
        {
            auto token = SleepInhibitor::hold(QStringLiteral("Restoring a stick backup"));
            assert(SleepInhibitor::activeHolds() == 1);
            assert(!SleepInhibitor::granted() && "a refusal must not be reported as granted");
        }
        assert(counts->releases == releasesBefore && "a refused inhibitor must not be released");
        counts->refuse = false;
        {
            auto token = SleepInhibitor::hold(QStringLiteral("Restoring a stick backup"));
            assert(counts->acquires == acquiresBefore + 2 && counts->held && "the next hold asks again");
        }
        assert(!counts->held);
        std::cout << "case 4 (a refusal costs nothing and is asked again next time) OK\n";
    }

    // Case 5: the address an AppImage is given for logind's bus.
    {
        const QString run = QStringLiteral("/run/dbus/system_bus_socket");
        const QString varRun = QStringLiteral("/var/run/dbus/system_bus_socket");
        const auto both = [](const QString &) { return true; };
        const auto onlyVarRun = [&](const QString &path) { return path == varRun; };
        const auto none = [](const QString &) { return false; };
        assert(SleepInhibitor::appImageSystemBus(true, {}, both) == QStringLiteral("unix:path=") + run);
        assert(SleepInhibitor::appImageSystemBus(true, {}, onlyVarRun) == QStringLiteral("unix:path=") + varRun);
        assert(SleepInhibitor::appImageSystemBus(true, {}, none).isEmpty());
        assert(SleepInhibitor::appImageSystemBus(true, "unix:path=/mine", both).isEmpty() && "the user's own stays");
        assert(SleepInhibitor::appImageSystemBus(false, {}, both).isEmpty() && "only in an AppImage");
        std::cout << "case 5 (the system bus address an AppImage is given) OK\n";
    }

    SleepInhibitor::setBackendForTesting(nullptr);
    std::cout << "sleep_inhibitor_test: all cases passed\n";
    return 0;
}
