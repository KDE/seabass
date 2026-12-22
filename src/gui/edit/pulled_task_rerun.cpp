// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/pulled_task_rerun.hpp"

#include "gui/edit/carry_on_check.hpp"

#include "application/path_key.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>

namespace seabass::gui
{

namespace
{

// The catalogs of `stick` that are there now.
QStringList catalogsOn(const PulledTaskRerun::Stick &stick)
{
    QStringList candidates;
    if (!stick.rekordboxPath.isEmpty()) {
        const std::filesystem::path rekordbox = pathFromUtf8(stick.rekordboxPath.toStdString()) / "rekordbox";
        candidates << pathToQString(rekordbox / "export.pdb") << pathToQString(rekordbox / "exportLibrary.db");
    }
    if (!stick.enginePath.isEmpty()) {
        candidates << pathToQString(pathFromUtf8(stick.enginePath.toStdString()) / "Database2" / "m.db");
    }
    QStringList there;
    for (const QString &path : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(pathFromUtf8(path.toStdString()), ec)) {
            there << path;
        }
    }
    return there;
}

}  // namespace

PulledTaskRerun::PulledTaskRerun(QObject *parent) : QObject(parent), m_watch(this)
{
    connect(&StickEvents::instance(), &StickEvents::stickGone, this, &PulledTaskRerun::onStickGone);
    connect(&m_watch, &StickReturnWatch::cameBackClean, this, &PulledTaskRerun::onCameBackClean);
    connect(&m_watch, &StickReturnWatch::cameBackWithProblems, this, &PulledTaskRerun::onCameBackWithProblems);
    connect(&m_watch, &StickReturnWatch::armedChanged, this, &PulledTaskRerun::waitingChanged);
    // The library compared is read the same way at begin() and when the
    // stick is back: from the mount, off the GUI thread under the watch's
    // time limit, so not through the registry and its media controller.
    m_watch.setLibraryIdAt([](const QString &mountPoint) { return EditSessionRegistry::libraryIdReadFromMount(mountPoint); });
    // A write cut by a pull usually ends before the stick list hears of the
    // pull (debounce and a detect run first): a pull announced shortly
    // after a run that wrote nothing still counts as having stopped it.
    m_settle.setSingleShot(true);
    m_settle.setInterval(5000);
    // A stick pulled to stop a task and plugged in much later must not
    // start it again by itself.
    m_waitLimit.setSingleShot(true);
    m_waitLimit.setInterval(5 * 60 * 1000);
    connect(&m_waitLimit, &QTimer::timeout, this, &PulledTaskRerun::cancel);
}

PulledTaskRerun::~PulledTaskRerun() = default;

void PulledTaskRerun::begin(const QString &what, const std::vector<Stick> &sticks)
{
    m_watch.disarm();
    m_settle.stop();
    m_waitLimit.stop();
    setCarryOnOffered(false);
    m_carryOnWait = false;
    // One run again per run the user started: a stick that keeps dropping
    // out does not keep starting it.
    m_thisIsRerun = m_inRerun;
    if (!m_inRerun) {
        m_heldToast.clear();
    }
    m_what = what;
    m_sticks.clear();
    m_pulled.clear();
    auto *registry = EditSessionRegistry::instance();
    for (const Stick &stick : sticks) {
        if (stick.mountPoint.isEmpty()) {
            continue;
        }
        const bool seen = std::any_of(m_sticks.begin(), m_sticks.end(), [&](const Tracked &tracked) {
            return application::samePath(tracked.stick.mountPoint.toStdString(), stick.mountPoint.toStdString());
        });
        if (seen) {
            continue;  // a copy within one stick is one stick to wait for
        }
        m_sticks.push_back({stick, registry->strongStickIdentityAt(stick.mountPoint),
                            stick.libraryMayBeReplaced ? QString()
                                                       : EditSessionRegistry::libraryIdReadFromMount(stick.mountPoint),
                            catalogsOn(stick)});
    }
    m_running = true;
}

void PulledTaskRerun::end(bool nothingWritten, bool lateCounts, bool nothingWaits)
{
    if (!m_running) {
        return;
    }
    m_running = false;
    m_heldToast.clear();
    if (nothingWaits) {
        m_pulled.clear();
        return;
    }
    // Something written is never run again by itself, only offered.
    m_carryOnWait = !nothingWritten;
    if (m_pulled.empty()) {
        if (lateCounts) {
            m_settle.start();  // the pull may be announced in a moment
        }
        return;
    }
    armIfOnePulled();
}

void PulledTaskRerun::armIfOnePulled()
{
    // Only one stick can be waited for; two gone is for the user to start
    // again.
    // The user presses "Carry on", so a run that began as a re-run may
    // offer it too.
    if (m_pulled.size() != 1 || (m_thisIsRerun && !m_carryOnWait)) {
        m_pulled.clear();
        return;
    }
    // Every stick the task works on must be one that can be told apart
    // from another: the re-run checks each is still the very stick, and
    // nobody is there to confirm a stick swapped in meanwhile.
    const bool allKnown = std::all_of(m_sticks.begin(), m_sticks.end(), [](const Tracked &tracked) {
        return !tracked.strongId.isEmpty() && (tracked.stick.libraryMayBeReplaced || !tracked.libraryId.isEmpty());
    });
    if (!allKnown) {
        m_pulled.clear();
        return;
    }
    const Tracked &gone = m_sticks[static_cast<std::size_t>(m_pulled.front())];
    m_watch.arm(gone.stick.mountPoint, gone.strongId, gone.libraryId, gone.stick.rekordboxPath,
                gone.stick.enginePath, gone.catalogs);
    // Nothing starts by itself from a "Carry on" wait, so it may last.
    if (!m_carryOnWait) {
        m_waitLimit.start();
    }
}

void PulledTaskRerun::cancel()
{
    m_watch.disarm();
    m_settle.stop();
    m_waitLimit.stop();
    m_running = false;
    m_pulled.clear();
    m_heldToast.clear();
    m_carryOnWait = false;
    setCarryOnOffered(false);
}

void PulledTaskRerun::offerCarryOnInstead()
{
    if (m_inRerun) {
        setCarryOnOffered(true);
    }
}

bool PulledTaskRerun::takeCarryOn()
{
    if (!m_carryOnOffered) {
        return false;
    }
    setCarryOnOffered(false);
    return true;
}

void PulledTaskRerun::returnCarryOn()
{
    setCarryOnOffered(true);
}

void PulledTaskRerun::setCarryOnOffered(bool offered)
{
    if (m_carryOnOffered != offered) {
        m_carryOnOffered = offered;
        emit carryOnChanged();
    }
}

void PulledTaskRerun::announceWhenStarted()
{
    if (m_inRerun) {
        m_holdToast = true;
    }
}

void PulledTaskRerun::started()
{
    if (m_running && !m_heldToast.isEmpty()) {
        EditSessionRegistry::instance()->announceTaskRunsAgain(m_heldToast);
    }
    m_heldToast.clear();
}

void PulledTaskRerun::onStickGone(const QString &mountPoint)
{
    for (std::size_t i = 0; i < m_sticks.size(); ++i) {
        if (!application::samePath(m_sticks[i].stick.mountPoint.toStdString(), mountPoint.toStdString())) {
            continue;
        }
        if (m_carryOnOffered) {
            // Gone again: what was checked is no longer known.
            cancel();
            emit offerLostToAPull();
            return;
        }
        if (m_watch.armed()) {
            // Another of its sticks went while waiting: the user is at it,
            // nothing runs by itself.
            if (std::find(m_pulled.begin(), m_pulled.end(), static_cast<int>(i)) == m_pulled.end()) {
                cancel();
            }
            return;
        }
        if (!m_running && !m_settle.isActive()) {
            return;
        }
        if (std::find(m_pulled.begin(), m_pulled.end(), static_cast<int>(i)) == m_pulled.end()) {
            m_pulled.push_back(static_cast<int>(i));
        }
    }
    if (!m_running && m_settle.isActive() && !m_pulled.empty()) {
        m_settle.stop();
        armIfOnePulled();
    }
}

void PulledTaskRerun::onCameBackClean()
{
    m_waitLimit.stop();
    if (!allSticksStillThere()) {
        cancel();
        return;
    }
    m_pulled.clear();
    if (m_carryOnWait) {
        m_carryOnWait = false;
        setCarryOnOffered(true);
        return;
    }
    const QString what = m_what;
    m_heldToast.clear();
    m_holdToast = false;
    m_inRerun = true;
    emit rerunNow();
    m_inRerun = false;
    // Said only once it really runs again: begin() is called again by a
    // start that got as far as holding its sticks, or, for a task that
    // lists again first, at started().
    if (m_running) {
        const QString toast =
            what + QStringLiteral(" stopped when the USB Stick was pulled out. It is back, so it runs again.");
        if (m_holdToast) {
            m_heldToast = toast;
        } else {
            EditSessionRegistry::instance()->announceTaskRunsAgain(toast);
        }
    }
    m_holdToast = false;
}

bool PulledTaskRerun::allSticksStillThere() const
{
    // Every stick must still be the very one recorded at begin(): the one
    // back too, which could have gone again while it was checked.
    auto *registry = EditSessionRegistry::instance();
    for (const Tracked &tracked : m_sticks) {
        if (registry->strongStickIdentityAt(tracked.stick.mountPoint) != tracked.strongId) {
            return false;
        }
    }
    return true;
}

void PulledTaskRerun::onCameBackWithProblems(const QStringList &problems)
{
    const QString what = m_what;
    // Findings come as sentences or as phrases: no full stop inside the
    // one sentence they are joined into.
    QStringList findings;
    bool blocking = false;
    for (QString finding : problems) {
        blocking = blocking || problemBlocksAnyWrite(finding.toStdString());
        while (finding.endsWith(QLatin1Char('.'))) {
            finding.chop(1);
        }
        findings << finding.trimmed();
    }
    // A task that puts whole files back (a restore) carries on past what
    // is wrong with the files: it writes them again. Not past a stick it
    // cannot write or cannot name.
    if (m_damageStillOffersCarryOn && m_carryOnWait && !blocking) {
        m_waitLimit.stop();
        if (!allSticksStillThere()) {
            cancel();
            return;
        }
        m_pulled.clear();
        m_carryOnWait = false;
        setCarryOnOffered(true);
        emit backWithAdvice(what + QStringLiteral(" stopped when the USB Stick was pulled out. It is back, but ")
                            + findings.join(QStringLiteral("; "))
                            + QStringLiteral(". Run Check and Repair on the stick first, then Carry On. Carry On "
                                             "puts back only the files the backup holds: a damaged file the backup "
                                             "does not hold stays as it is."));
        return;
    }
    cancel();
    emit backWithProblems(what + QStringLiteral(" stopped when the USB Stick was pulled out. It is back, but ")
                          + findings.join(QStringLiteral("; "))
                          + QStringLiteral(". Run Check and Repair on the stick, or restore it from a backup."));
}

}  // namespace seabass::gui
