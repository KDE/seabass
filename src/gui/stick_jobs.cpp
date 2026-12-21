// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/stick_jobs.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"

#include <QDebug>
#include <QVariantMap>

#include <algorithm>

namespace seabass::gui
{

StickJobs *StickJobs::instance()
{
    // Never destroyed, as ListenPasses: a controller still running at the
    // very end (the window was asked, see Main.qml) is not waited for on
    // the way out of the process.
    static StickJobs *jobs = new StickJobs();
    return jobs;
}

StickJobs *StickJobs::create(QQmlEngine *, QJSEngine *)
{
    StickJobs *jobs = instance();
    QJSEngine::setObjectOwnership(jobs, QJSEngine::CppOwnership);
    return jobs;
}

StickJobs::StickJobs()
{
    // startRefusal follows the registry: a job's hold, and its end.
    connect(EditSessionRegistry::instance(), &EditSessionRegistry::stateChanged, this, &StickJobs::settleLater);
}

StickJobs::Job *StickJobs::find(QObject *controller)
{
    for (Job &job : m_jobs) {
        if (job.controller == controller) {
            return &job;
        }
    }
    return nullptr;
}

QObject *StickJobs::openBackup(const QString &rekordboxPath, const QString &enginePath)
{
    const QString anyPath = enginePath.isEmpty() ? rekordboxPath : enginePath;
    const QString root = anyPath.isEmpty() ? QString() : pathToQString(pathFromQString(anyPath).parent_path());
    for (Job &job : m_jobs) {
        if (!job.restore && job.controller && !root.isEmpty() && job.stickRoot == root) {
            ++job.pages;
            settleLater();
            return job.controller;
        }
    }
    auto *controller = new StickBackupController(this);
    QJSEngine::setObjectOwnership(controller, QJSEngine::CppOwnership);
    Job job;
    job.controller = controller;
    job.stickRoot = root;
    job.pages = 1;
    m_jobs.push_back(job);
    watch(m_jobs.back());
    settleLater();
    return controller;
}

QObject *StickJobs::openRestore(const QString &defaultBackupDirectory)
{
    for (Job &job : m_jobs) {
        auto *restore = qobject_cast<RestoreStickBackupController *>(job.controller);
        if (job.restore && restore && (restore->restoring() || !job.unseen.isEmpty())) {
            ++job.pages;
            settleLater();
            return restore;
        }
    }
    auto *controller = new RestoreStickBackupController(this);
    QJSEngine::setObjectOwnership(controller, QJSEngine::CppOwnership);
    controller->setDefaultBackupDirectory(defaultBackupDirectory);
    Job job;
    job.controller = controller;
    job.restore = true;
    job.pages = 1;
    m_jobs.push_back(job);
    watch(m_jobs.back());
    settleLater();
    return controller;
}

void StickJobs::watch(Job &job)
{
    QObject *controller = job.controller;
    // Kept while no page has the controller: a page that has it shows it
    // itself. Looked up again each time, since the list moves.
    const auto keepIfUnseen = [this, controller](QVariantMap item) {
        Job *found = find(controller);
        if (found && found->pages == 0) {
            found->unseen.append(item);
            settleLater();
        }
    };
    if (auto *backup = qobject_cast<StickBackupController *>(controller)) {
        connect(backup, &StickBackupController::busyChanged, this, &StickJobs::settleLater);
        connect(backup, &StickBackupController::pendingCancelDecisionChanged, this, &StickJobs::settleLater);
        connect(backup, &StickBackupController::actionFeedback, this, [keepIfUnseen](const QString &message, bool isError) {
            keepIfUnseen({{QStringLiteral("kind"), QStringLiteral("feedback")},
                          {QStringLiteral("message"), message},
                          {QStringLiteral("isError"), isError},
                          {QStringLiteral("title"), QString()}});
        });
        connect(backup, &StickBackupController::verifyFailed, this, [keepIfUnseen](const QString &detail) {
            keepIfUnseen({{QStringLiteral("kind"), QStringLiteral("verifyFailed")},
                          {QStringLiteral("message"), detail},
                          {QStringLiteral("isError"), true},
                          {QStringLiteral("title"), QString()}});
        });
    } else if (auto *restore = qobject_cast<RestoreStickBackupController *>(controller)) {
        connect(restore, &RestoreStickBackupController::busyChanged, this, &StickJobs::settleLater);
        connect(restore, &RestoreStickBackupController::actionFeedback, this,
                [keepIfUnseen](const QString &message, bool isError, const QString &title) {
                    keepIfUnseen({{QStringLiteral("kind"), QStringLiteral("feedback")},
                                  {QStringLiteral("message"), message},
                                  {QStringLiteral("isError"), isError},
                                  {QStringLiteral("title"), title}});
                });
        connect(restore, &RestoreStickBackupController::stickContentsChanged, this, &StickJobs::stickContentsChanged);
    }
}

void StickJobs::close(QObject *controller)
{
    if (Job *job = find(controller)) {
        job->pages = std::max(0, job->pages - 1);
        settleLater();
    }
}

QVariantList StickJobs::takeUnseen(QObject *controller)
{
    Job *job = find(controller);
    if (!job) {
        return {};
    }
    QVariantList unseen;
    unseen.swap(job->unseen);
    settleLater();
    return unseen;
}

void StickJobs::setCloseWhenDone(bool on)
{
    if (m_closeWhenDone == on) {
        return;
    }
    m_closeWhenDone = on;
    if (on) {
        m_closeNotice.clear();
    }
    settleLater();
}

void StickJobs::stopAll()
{
    m_stopping = true;
    m_closeNotice.clear();
    for (const Job &job : m_jobs) {
        if (auto *backup = qobject_cast<StickBackupController *>(job.controller)) {
            backup->cancel();
        } else if (auto *restore = qobject_cast<RestoreStickBackupController *>(job.controller)) {
            if (restore->restoring()) {
                restore->cancel();
            }
        }
    }
    settleLater();
}

bool StickJobs::busy(const Job &job)
{
    if (auto *backup = qobject_cast<StickBackupController *>(job.controller)) {
        return backup->busy();
    }
    if (auto *restore = qobject_cast<RestoreStickBackupController *>(job.controller)) {
        return restore->restoring();
    }
    return false;
}

bool StickJobs::pendingDecision(const Job &job)
{
    auto *backup = qobject_cast<StickBackupController *>(job.controller);
    return backup && backup->pendingCancelDecision();
}

bool StickJobs::running() const
{
    return std::any_of(m_jobs.begin(), m_jobs.end(), [this](const Job &job) {
        // With Stop and close or Close when done, a cancelled backup's
        // keep is still to come, unless it was refused.
        return busy(job) || (keepsByItself() && pendingDecision(job) && !job.keepRefused);
    });
}

QVariantList StickJobs::jobs() const
{
    QVariantList list;
    for (const Job &job : m_jobs) {
        if (job.controller) {
            list.append(QVariant::fromValue(job.controller.data()));
        }
    }
    return list;
}

QString StickJobs::startRefusal() const
{
    return EditSessionRegistry::instance()->stickJobStartRefusal();
}

QString StickJobs::runningKind() const
{
    for (const Job &job : m_jobs) {
        if (!busy(job)) {
            continue;
        }
        if (auto *backup = qobject_cast<StickBackupController *>(job.controller)) {
            return backup->activity();
        }
        return QStringLiteral("restore");
    }
    return {};
}

QString StickJobs::runningName() const
{
    for (const Job &job : m_jobs) {
        if (!busy(job)) {
            continue;
        }
        if (auto *backup = qobject_cast<StickBackupController *>(job.controller)) {
            return backup->stickLabel().isEmpty() ? EditSessionRegistry::instance()->jobStickName(backup->stickRoot())
                                                  : backup->stickLabel();
        }
        if (auto *restore = qobject_cast<RestoreStickBackupController *>(job.controller)) {
            return EditSessionRegistry::instance()->jobStickName(restore->restoreTarget());
        }
    }
    return {};
}

void StickJobs::settleLater()
{
    if (m_settleQueued) {
        return;
    }
    m_settleQueued = true;
    QMetaObject::invokeMethod(this, &StickJobs::settle, Qt::QueuedConnection);
}

void StickJobs::settle()
{
    m_settleQueued = false;
    // Stop and close, or Close when done: a backup cancelled keeps what
    // it copied. Asked here, after the run's own end has been handled, not
    // inside it. A keep that is refused (another task or instance has the
    // library) is not asked again and holds the window no longer: the
    // copied part is left to the archive's journal recovery, which the
    // next open of the backup does, and the window says so in one line.
    if (keepsByItself()) {
        for (Job &job : m_jobs) {
            auto *backup = qobject_cast<StickBackupController *>(job.controller);
            if (!backup || job.keepRefused || !backup->pendingCancelDecision() || backup->busy()) {
                continue;
            }
            backup->keepPartial();
            if (!backup->busy() && backup->pendingCancelDecision()) {
                job.keepRefused = true;
                const QString name = backup->stickLabel().isEmpty() ? QStringLiteral("the stick") : backup->stickLabel();
                m_closeNotice = QStringLiteral(
                                    "The backup of %1 stopped, but what it copied this time could not be kept now: "
                                    "another task is using the stick. The backup goes back to how it was the next "
                                    "time Seabass opens it; back up again then.")
                                    .arg(name);
                qWarning().noquote() << "StickJobs: the keep of a cancelled backup of" << name
                                     << "was refused; left to the archive's journal recovery";
            }
        }
    }
    // Let go of what has nothing left to show and no page.
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
        const bool idle = !busy(*it) && !pendingDecision(*it) && it->unseen.isEmpty();
        if (!it->controller || (it->pages == 0 && idle)) {
            if (it->controller) {
                it->controller->deleteLater();
            }
            it = m_jobs.erase(it);
        } else {
            ++it;
        }
    }
    const bool runs = running();
    if (m_stopping && !runs) {
        m_stopping = false;
    }
    QString state = QString::number(runs) + QLatin1Char('|') + QString::number(m_stopping) + QLatin1Char('|')
        + QString::number(m_closeWhenDone) + QLatin1Char('|') + m_closeNotice + QLatin1Char('|')
        + startRefusal() + QLatin1Char('|') + runningKind() + QLatin1Char('|') + runningName();
    for (const Job &job : m_jobs) {
        state += QLatin1Char('|') + QString::number(reinterpret_cast<quintptr>(job.controller.data()));
    }
    if (state != m_lastState) {
        m_lastState = state;
        emit changed();
    }
}

}  // namespace seabass::gui
