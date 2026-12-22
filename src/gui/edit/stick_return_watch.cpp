// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/stick_return_watch.hpp"

#include "application/path_key.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <QFuture>
#include <QScopeGuard>

#include <atomic>
#include <filesystem>
#include <system_error>

namespace seabass::gui
{

namespace
{

// How long the check may take before it counts as "could not check": a
// quick_check of a large Engine database on a slow stick takes a while,
// a stick that hangs takes forever.
constexpr int DefaultTimeLimitMs = 60000;

const char *const AnotherLibrary = StickAnotherLibrary;
const char *const UnknownLibrary = StickUnknownLibrary;
const char *const MountedReadOnly = StickMountedReadOnly;

}  // namespace

StickReturnWatch::StickReturnWatch(QObject *parent)
    : QObject(parent), m_check(&stickProblemsBeforeCarryingOn),
      m_readOnlyAt(&infrastructure::media::isMountedReadOnly)
{
    m_timer.setSingleShot(true);
    m_timer.setInterval(DefaultTimeLimitMs);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_checking) {
            finish({StickCheckTimedOut});
        }
    });
    connect(&StickEvents::instance(), &StickEvents::stickBack, this, &StickReturnWatch::onStickBack);
}

// A check still running is left to end on its own: it reads copies only,
// and waiting here for a stick that hangs would freeze the window.
StickReturnWatch::~StickReturnWatch() = default;

void StickReturnWatch::arm(const QString &mountPoint, const QString &strongId, const QString &libraryId,
                           const QString &rekordboxPath, const QString &enginePath,
                           const QStringList &mustStillBeThere)
{
    disarm();
    m_armed = true;
    m_mountPoint = mountPoint;
    m_strongId = strongId;
    m_libraryId = libraryId;
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    m_mustStillBeThere = mustStillBeThere;
    emit armedChanged();
}

void StickReturnWatch::disarm()
{
    ++*m_run;
    const bool wasArmed = m_armed;
    m_armed = false;
    m_checking = false;
    m_timer.stop();
    if (wasArmed) {
        emit armedChanged();
    }
}

void StickReturnWatch::onStickBack(const QString &mountPoint, const QString &identityStrength,
                                   const QString &strongId)
{
    if (!m_armed || m_checking) {
        return;
    }
    if (!application::samePath(mountPoint.toStdString(), m_mountPoint.toStdString())) {
        return;
    }
    // An empty strength is MediaController saying "a stick nobody waited
    // for" (#229), even when its strong id is known.
    if (identityStrength.isEmpty() || strongId.isEmpty() || m_strongId.isEmpty() || strongId != m_strongId) {
        // Another stick at the place, one nobody can tell apart, or one
        // nobody waited for: the task keeps waiting for its own.
        return;
    }
    if (m_previousCheckRunning && m_previousCheckRunning->load()) {
        // The last check of this stick never came back and still holds a
        // thread; another would only pile up behind it.
        finish({StickCheckTimedOut});
        return;
    }

    m_checking = true;
    m_timer.start();
    const int run = *m_run;
    const std::weak_ptr<int> token = m_run;
    const std::string rekordbox = m_rekordboxPath.toStdString();
    const std::string engine = m_enginePath.toStdString();
    std::vector<std::string> mustStillBeThere;
    for (const QString &path : m_mustStillBeThere) {
        mustStillBeThere.push_back(path.toStdString());
    }
    auto running = std::make_shared<std::atomic<bool>>(true);
    m_previousCheckRunning = running;
    // Cleared when the work goes away: after it ran on its thread, or
    // straight away when no thread could be had for it.
    const std::shared_ptr<void> clearWhenGone(nullptr, [running](void *) { *running = false; });
    // The library id is read here too, not on the GUI thread: finding it
    // may read the stick, and a stick that hangs must meet the time limit.
    // It is asked of the armed place: the stick came back at the same one.
    runRead([check = m_check, readOnlyAt = m_readOnlyAt, libraryIdAt = m_libraryIdAt, mountPoint = m_mountPoint,
             libraryId = m_libraryId, rekordbox, engine, mustStillBeThere, clearWhenGone, running] {
        // Done as soon as it returns, not only once its thread lets go of
        // it: a return right after a check that just ended is checked, not
        // answered "not in time".
        const auto done = qScopeGuard([running] { *running = false; });
        if (libraryIdAt && !libraryId.isEmpty()) {
            const QString now = libraryIdAt(mountPoint);
            if (now.isEmpty()) {
                return std::vector<std::string>{UnknownLibrary};
            }
            if (now != libraryId) {
                // The same stick with another library on it now: what the
                // task planned was for the one that went.
                return std::vector<std::string>{AnotherLibrary};
            }
        }
        // A catalog that was there when the task began and is gone now:
        // what the task would do again was planned for a stick with it.
        std::vector<std::string> missing;
        for (const std::string &path : mustStillBeThere) {
            std::error_code ec;
            if (!std::filesystem::exists(pathFromUtf8(path), ec) && !ec) {
                missing.push_back(pathToUtf8(
                                      pathFromUtf8(path).filename())
                                  + " is no longer on the USB Stick");
            } else if (ec) {
                missing.push_back("Seabass could not tell whether "
                                  + pathToUtf8(pathFromUtf8(path).filename())
                                  + " is still on the USB Stick");
            }
        }
        if (!missing.empty()) {
            // A catalog gone and the stick read-only: Carry On could not
            // put it back either, so say both (review SHOULD).
            if (readOnlyAt(mountPoint.toStdString())) {
                missing.insert(missing.begin(), MountedReadOnly);
            }
            return missing;
        }
        if (rekordbox.empty() && engine.empty() && readOnlyAt(mountPoint.toStdString())) {
            // Nothing to read on it: what can be checked is that it is
            // still writable. The check itself is still asked otherwise
            // (the real one finds nothing to read; a stand-in answers).
            return std::vector<std::string>{MountedReadOnly};
        }
        return check(rekordbox, engine);
    })
        .then(this, [this, run, token](const std::vector<std::string> &problems) {
            const auto current = token.lock();
            if (!current || *current != run || !m_checking) {
                return;
            }
            finish(problems);
        })
        .onFailed(this, [this, run, token] {
            const auto current = token.lock();
            if (!current || *current != run || !m_checking) {
                return;
            }
            finish({StickCheckUnreadable});
        });
}

void StickReturnWatch::finish(const std::vector<std::string> &problems)
{
    disarm();
    if (problems.empty()) {
        emit cameBackClean();
        return;
    }
    QStringList found;
    for (const std::string &problem : problems) {
        found << QString::fromStdString(problem);
    }
    emit cameBackWithProblems(found);
}

}  // namespace seabass::gui
