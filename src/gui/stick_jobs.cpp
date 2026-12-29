// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/stick_jobs.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"

#include <QDebug>
#include <QVariantMap>

#include <algorithm>
#include <utility>

namespace seabass::gui
{

StickJobItem::StickJobItem(StickJobs *jobs, QObject *controller, bool restore, const QString &rekordboxPath,
                           const QString &enginePath)
    : QObject(jobs)
    , m_jobs(jobs)
    , m_controller(controller)
    , m_restore(restore)
    , m_rekordboxPath(rekordboxPath)
    , m_enginePath(enginePath)
{
    QJSEngine::setObjectOwnership(this, QJSEngine::CppOwnership);
}

QString StickJobItem::stickName() const
{
    if (auto *backup = qobject_cast<StickBackupController *>(m_controller)) {
        return backup->stickLabel().isEmpty() ? EditSessionRegistry::instance()->jobStickName(backup->stickRoot())
                                              : backup->stickLabel();
    }
    if (auto *restore = qobject_cast<RestoreStickBackupController *>(m_controller)) {
        return restore->restoreTarget().isEmpty() ? QString()
                                                  : EditSessionRegistry::instance()->jobStickName(restore->restoreTarget());
    }
    return {};
}

void StickJobItem::resultShown()
{
    m_jobs->resultShown(m_controller);
}

void StickJobItem::dismiss()
{
    m_jobs->dismiss(m_controller);
}

void StickJobItem::setHasPage(bool hasPage)
{
    if (m_hasPage != hasPage) {
        m_hasPage = hasPage;
        emit changed();
    }
}

void StickJobItem::setNotice(const QString &notice)
{
    if (m_notice != notice) {
        m_notice = notice;
        emit changed();
    }
}

void StickJobItem::setResult(const QVariantMap &result)
{
    if (m_result != result) {
        m_result = result;
        emit changed();
    }
}

void StickJobItem::appendToMessage(const QString &sentence)
{
    const QString message = m_result.value(QStringLiteral("message")).toString();
    m_result.insert(QStringLiteral("message"), message.isEmpty() ? sentence : message + QLatin1Char(' ') + sentence);
    emit changed();
}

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
            // The page says it now, inline: off the bar.
            job.resultOpen = false;
            job.item->setResult({});
            job.item->setHasPage(true);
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
    job.item = new StickJobItem(this, controller, false, rekordboxPath, enginePath);
    job.item->setHasPage(true);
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
            job.resultOpen = false;
            job.item->setResult({});
            job.item->setHasPage(true);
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
    job.item = new StickJobItem(this, controller, true, QString(), QString());
    job.item->setHasPage(true);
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
    // How it ended, for the bar, while no page has it (a page says it
    // itself, inline).
    // A page that is open but not in front (none is pushed over the backup
    // page today) says it itself as well: the bar's row then ends with no
    // line.
    const auto ended = [this, controller](const QString &kind, const QString &message, int unread) {
        Job *found = find(controller);
        if (found && found->pages == 0) {
            found->resultOpen = true;
            found->item->setResult({{QStringLiteral("kind"), kind},
                                    {QStringLiteral("message"), message},
                                    {QStringLiteral("unread"), unread}});
            settleLater();
        }
    };
    if (auto *backup = qobject_cast<StickBackupController *>(controller)) {
        connect(backup, &StickBackupController::outcome, this, ended);
        connect(backup, &StickBackupController::busyChanged, this, &StickJobs::settleLater);
        // The bar's Keep, refused because another program or Seabass window
        // holds the lock: said on the row (a page has its own dialog).
        connect(backup, &StickBackupController::lockRefused, this, [this, controller] {
            Job *found = find(controller);
            if (found && found->pages == 0 && pendingDecision(*found)) {
                found->item->setNotice(QStringLiteral("Not kept yet: ") + lockRefusalReason()
                                       + QStringLiteral(". Close it there, then press Keep what was copied "
                                                        "again."));
            }
        });
        connect(backup, &StickBackupController::pendingCancelDecisionChanged, this, &StickJobs::settleLater);
        connect(backup, &StickBackupController::actionFeedback, this, [keepIfUnseen](const QString &message, bool isError) {
            keepIfUnseen({{QStringLiteral("kind"), QStringLiteral("feedback")},
                          {QStringLiteral("message"), message},
                          {QStringLiteral("isError"), isError},
                          {QStringLiteral("title"), QString()}});
        });
        connect(backup, &StickBackupController::verifyFailed, this,
                [this, controller](const QString &detail, const QVariantMap &verified) {
                    // Also with a page, when that is another stick's: it
                    // does not ask (#649).
                    Job *found = find(controller);
                    if (found && (found->pages == 0 || verified.value(QStringLiteral("anotherStickThere")).toBool())) {
                        found->unseen.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("verifyFailed")},
                                                         {QStringLiteral("message"), detail},
                                                         {QStringLiteral("isError"), true},
                                                         {QStringLiteral("title"), QString()},
                                                         {QStringLiteral("backup"), verified}});
                        settleLater();
                    }
                });
    } else if (auto *restore = qobject_cast<RestoreStickBackupController *>(controller)) {
        connect(restore, &RestoreStickBackupController::outcome, this, ended);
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
        job->item->setHasPage(job->pages > 0);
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
    auto *backup = qobject_cast<StickBackupController *>(controller);
    const QString here = backup ? backup->stickIdAtRead() : QString();
    QVariantList told;
    for (const QVariant &value : std::as_const(unseen)) {
        QVariantMap item = value.toMap();
        if (item.value(QStringLiteral("kind")).toString() == QStringLiteral("verifyFailed")) {
            const QString askedFor =
                item.value(QStringLiteral("backup")).toMap().value(QStringLiteral("stickId")).toString();
            if (here.isEmpty() || askedFor.isEmpty()) {
                item[QStringLiteral("kind")] = QStringLiteral("feedback");
                item[QStringLiteral("message")] = QStringLiteral("%1 This backup is likely corrupt. To delete it, open "
                                                                 "Manage Backups.")
                                                      .arg(item.value(QStringLiteral("message")).toString());
            } else if (here != askedFor) {
                job->unseen.append(value);
                continue;
            }
        }
        told.append(item);
    }
    settleLater();
    return told;
}

void StickJobs::resultShown(QObject *controller)
{
    Job *job = find(controller);
    if (!job) {
        return;
    }
    // What the bar said: not said again by the page. A verify that failed
    // is a question only the page asks, so it stays for it.
    job->unseen.removeIf([](const QVariant &item) {
        return item.toMap().value(QStringLiteral("kind")).toString() != QStringLiteral("verifyFailed");
    });
    settleLater();
}

void StickJobs::dismiss(QObject *controller)
{
    if (Job *job = find(controller)) {
        resultShown(controller);
        job->resultOpen = false;
        job->item->setResult({});
        settleLater();
    }
}

QVariantList StickJobs::items() const
{
    QVariantList list;
    for (const Job &job : m_jobs) {
        if (job.controller && job.item) {
            list.append(QVariant::fromValue(static_cast<QObject *>(job.item)));
        }
    }
    return list;
}

void StickJobs::setCloseWhenDone(bool on)
{
    if (m_closeWhenDone == on) {
        return;
    }
    m_closeWhenDone = on;
    if (on) {
        m_closeNotice.clear();
        forgetRefusedKeeps();
    }
    settleLater();
}

QString StickJobs::lockRefusalReason()
{
    return QStringLiteral("another program or Seabass window holds the stick's lock");
}

void StickJobs::forgetRefusedKeeps()
{
    // A new way into closing (the last close was refused or taken back):
    // a keep refused then is asked again, rather than closing at once and
    // dropping the copied part without a word.
    for (Job &job : m_jobs) {
        job.keepRefused = false;
    }
}

bool StickJobs::holdsWindow(const Job &job)
{
    // A cancelled backup whose keep or discard is still to be answered
    // holds the window as a run does: closing asks first, and both closing
    // answers keep what was copied. Not once that keep was refused.
    return busy(job) || (pendingDecision(job) && !job.keepRefused);
}

bool StickJobs::forTestingKeepRefused(QObject *controller) const
{
    for (const Job &job : m_jobs) {
        if (job.controller == controller) {
            return job.keepRefused;
        }
    }
    return false;
}

void StickJobs::stopAll()
{
    m_stopping = true;
    m_closeNotice.clear();
    forgetRefusedKeeps();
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
    return std::any_of(m_jobs.begin(), m_jobs.end(), [](const Job &job) { return holdsWindow(job); });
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

bool StickJobs::importing() const
{
    return infrastructure::track_import::StickImportMarks::instance().any();
}

QString StickJobs::importRefusal(const QString &purpose, const QString &root) const
{
    return EditSessionRegistry::instance()->importStartRefusal(purpose, root);
}

QString StickJobs::runningKind() const
{
    for (const Job &job : m_jobs) {
        if (!holdsWindow(job)) {
            continue;
        }
        if (auto *backup = qobject_cast<StickBackupController *>(job.controller)) {
            // "decide" while a keep or discard runs; "pending" while it
            // waits to be answered.
            return backup->busy() ? backup->activity() : QStringLiteral("pending");
        }
        return QStringLiteral("restore");
    }
    return {};
}

QString StickJobs::runningName() const
{
    for (const Job &job : m_jobs) {
        if (!holdsWindow(job)) {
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
    // A refused keep is forgotten once nothing is left to decide (the page
    // answered, or a new run started): the next close asks again.
    for (Job &job : m_jobs) {
        if (job.item && (!pendingDecision(job) || busy(job))) {
            job.item->setNotice({});
        }
        if (job.keepRefused && !pendingDecision(job)) {
            job.keepRefused = false;
        }
    }
    if (keepsByItself()) {
        for (Job &job : m_jobs) {
            auto *backup = qobject_cast<StickBackupController *>(job.controller);
            if (!backup || job.keepRefused || !backup->pendingCancelDecision() || backup->busy()) {
                continue;
            }
            // The refusal's own reason, said by whoever refused it.
            QString reason;
            const auto held = connect(EditSessionRegistry::instance(), &EditSessionRegistry::directWriteRefused, this,
                                      [&reason](const QString &, const QString &, const QString &kind) {
                                          if (kind == QLatin1String("held")) {
                                              reason = QStringLiteral("another Seabass task is writing to the stick");
                                          } else if (kind == QLatin1String("readOnly")) {
                                              reason = QStringLiteral("the stick is open read only");
                                          } else if (kind == QLatin1String("oneAtATime")) {
                                              reason = QStringLiteral("another backup or restore runs");
                                          }
                                      });
            const auto locked = connect(backup, &StickBackupController::lockRefused, this, [&reason] {
                if (reason.isEmpty()) {
                    reason = lockRefusalReason();
                }
            });
            backup->keepPartial();
            disconnect(held);
            disconnect(locked);
            if (!backup->busy() && backup->pendingCancelDecision()) {
                job.keepRefused = true;
                const QString name = backup->stickLabel().isEmpty() ? QStringLiteral("the stick") : backup->stickLabel();
                if (reason.isEmpty()) {
                    reason = QStringLiteral("the stick could not be held for writing");
                }
                m_closeNotice = QStringLiteral(
                                    "The backup of %1 stopped, but what it copied this time could not be kept now: "
                                    "%2. Seabass drops that part the next time it opens this backup; back up again "
                                    "then.")
                                    .arg(name, reason);
                qWarning().noquote() << "StickJobs: the keep of a cancelled backup of" << name << "was refused ("
                                     << reason << "); left to the archive's journal recovery";
            }
        }
    }
    // A backup cut off by a pull runs again or offers Carry On only with
    // its page open (#232): with none, nothing runs by itself, and the user
    // is told so rather than the job going quietly with its result.
    // A restore likewise offers Carry On only on its page.
    for (Job &job : m_jobs) {
        auto *backup = qobject_cast<StickBackupController *>(job.controller);
        auto *restore = qobject_cast<RestoreStickBackupController *>(job.controller);
        if ((!backup && !restore) || job.pages > 0) {
            continue;
        }
        if (backup ? (backup->busy() || !backup->rerunPending()) : (restore->busy() || !restore->rerunPending())) {
            continue;
        }
        const bool pulled = backup ? backup->rerunHeardAPull() : restore->rerunHeardAPull();
        if (backup) {
            backup->dropRerun();
        } else {
            restore->dropRerun();
        }
        if (!pulled) {
            // Only listened for a late pull, which did not come: the run
            // failed for a reason of its own, which its result says.
            continue;
        }
        QString told;
        if (backup) {
            const QString name = backup->stickLabel().isEmpty()
                ? QStringLiteral("the USB Stick")
                : QStringLiteral("USB Stick %1").arg(backup->stickLabel());
            told = QStringLiteral("With its page closed, the backup of %1 does not run again by itself: "
                                  "open Full Stick Backup to start it again.")
                       .arg(name);
        } else {
            told = QStringLiteral("With its page closed, the restore onto %1 is not carried on: open Restore a "
                                  "Stick Backup to restore it again.")
                       .arg(restore->restoreTarget().isEmpty() ? QStringLiteral("the USB Stick")
                                                               : restore->restoreTarget());
        }
        // On the bar, where the user is now: after how the run ended,
        // which stays, when the row shows that; on its own when the page
        // had already said it. Then for the page too, when it is opened
        // again (Close on the bar takes both away): a row that newly shows
        // a result takes back what it said from the page's list
        // (resultShown()); one already showing does not.
        if (job.resultOpen) {
            if (job.item) {
                job.item->appendToMessage(told);
            }
            continue;
        }
        job.unseen.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("feedback")},
                                      {QStringLiteral("message"), told},
                                      {QStringLiteral("isError"), false}});
        if (job.item) {
            job.resultOpen = true;
            job.item->setResult({{QStringLiteral("kind"), QStringLiteral("notRerun")},
                                 {QStringLiteral("message"), told}});
        }
    }
    // Let go of what has nothing left to show and no page.
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
        const bool idle = !busy(*it) && !pendingDecision(*it) && it->unseen.isEmpty() && !it->resultOpen;
        if (!it->controller || (it->pages == 0 && idle)) {
            if (it->controller) {
                it->controller->deleteLater();
            }
            if (it->item) {
                it->item->deleteLater();
            }
            it = m_jobs.erase(it);
        } else {
            ++it;
        }
    }
    if (m_stopping && !running()) {
        m_stopping = false;
    }
    tellChanges();
}

void StickJobs::tellChanges()
{
    QString state = QString::number(running()) + QLatin1Char('|') + QString::number(m_stopping) + QLatin1Char('|')
        + QString::number(m_closeWhenDone) + QLatin1Char('|') + m_closeNotice + QLatin1Char('|')
        + startRefusal() + QLatin1Char('|') + QString::number(infrastructure::track_import::StickImportMarks::instance().generation())
        + QLatin1Char('|') + runningKind() + QLatin1Char('|') + runningName();
    for (const Job &job : m_jobs) {
        state += QLatin1Char('|') + QString::number(reinterpret_cast<quintptr>(job.controller.data()));
    }
    QList<QObject *> itemsNow;
    for (const Job &job : m_jobs) {
        if (job.controller && job.item) {
            itemsNow.append(job.item);
        }
    }
    if (state != m_lastState) {
        m_lastState = state;
        emit changed();
    }
    if (itemsNow != m_lastItems) {
        m_lastItems = itemsNow;
        emit itemsChanged();
    }
}

}  // namespace seabass::gui
