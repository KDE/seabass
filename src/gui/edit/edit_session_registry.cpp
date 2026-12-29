// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_root.hpp"
#include "gui/edit/edit_session_registry.hpp"

#include <QFutureWatcher>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <optional>
#include <set>

#include "application/path_key.hpp"
#include "gui/future_result.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/running_reads.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/system/process_liveness.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{
constexpr int HeartbeatIntervalMs = 15000;

EditSessionRegistry::StickIdentityProbe &stickIdentityProbe()
{
    static EditSessionRegistry::StickIdentityProbe probe;
    return probe;
}
}

EditSessionRegistry *EditSessionRegistry::instance()
{
    static EditSessionRegistry registry;
    return &registry;
}

EditSessionRegistry *EditSessionRegistry::create(QQmlEngine *, QJSEngine *)
{
    EditSessionRegistry *registry = instance();
    QJSEngine::setObjectOwnership(registry, QJSEngine::CppOwnership);
    return registry;
}

EditSessionRegistry::EditSessionRegistry()
    : EditSessionRegistry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(
          infrastructure::local::FileLibraryEditLockStore::defaultDirectory()))
{
}

EditSessionRegistry::EditSessionRegistry(std::unique_ptr<application::LibraryEditLockStore> store, QObject *parent)
    : QObject(parent),
      m_store(std::move(store)),
      m_instanceId(QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()),
      m_hostName(infrastructure::system::hostName())
{
    m_heartbeat.setInterval(HeartbeatIntervalMs);
    connect(&m_heartbeat, &QTimer::timeout, this, [this]() {
        for (auto &[id, session] : m_sessions) {
            session->heartbeat();
        }
        for (auto &[id, count] : m_directWrites) {
            if (count > 0) {
                m_store->heartbeat(id.toStdString(), m_instanceId);
            }
        }
    });
    m_heartbeat.start();
}

EditSessionRegistry::~EditSessionRegistry()
{
    if (m_mediaController) {
        m_mediaController->setEjectGuard({});
    }
    for (auto &[id, count] : m_directWrites) {
        if (count > 0) {
            m_store->release(id.toStdString(), m_instanceId);
        }
    }
    for (auto &[id, session] : m_sessions) {
        delete session;
    }
}

bool EditSessionRegistry::anyEditing() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->lockHeld() || session->dirty()) {
            return true;
        }
    }
    return anyWriting();
}

bool EditSessionRegistry::anyWriting() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->writing()) {
            return true;
        }
    }
    for (const auto &[id, count] : m_directWrites) {
        if (count > 0) {
            return true;
        }
    }
    return false;
}

QString EditSessionRegistry::ejectRefusal(const QString &libraryId, const QString &label) const
{
    const auto direct = m_directWrites.find(libraryId);
    const LibraryEditSession *session = findSession(libraryId);
    if (!(direct != m_directWrites.end() && direct->second > 0) && !(session && session->writing())) {
        return {};
    }
    return QStringLiteral("%1 is not ejected: Seabass is still working on it. Eject it when that is done.")
        .arg(label.isEmpty() ? QStringLiteral("The USB stick") : QStringLiteral("USB stick ") + label);
}

QVariantList EditSessionRegistry::dirtySessions() const
{
    QVariantList out;
    for (const auto &[id, session] : m_sessions) {
        if (session->dirty()) {
            out.append(QVariantMap{{QStringLiteral("libraryId"), id}, {QStringLiteral("stickLabel"), session->stickLabel()}});
        }
    }
    return out;
}

bool EditSessionRegistry::anyDirty() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->dirty()) {
            return true;
        }
    }
    return false;
}

QObject *EditSessionRegistry::mediaController() const
{
    return m_mediaController;
}

void EditSessionRegistry::setMediaController(QObject *controller)
{
    auto *media = qobject_cast<MediaController *>(controller);
    if (media == m_mediaController) {
        return;
    }
    if (m_mediaController) {
        disconnect(m_mediaController, nullptr, this, nullptr);
        m_mediaController->setEjectGuard({});
    }
    m_mediaController = media;
    if (m_mediaController) {
        m_mediaController->setEjectGuard([this](const QString &id, const QString &label) { return ejectRefusal(id, label); });
        connect(m_mediaController, &MediaController::stickRemoved, this, &EditSessionRegistry::onStickRemoved);
        connect(m_mediaController, &MediaController::stickReturned, this, &EditSessionRegistry::onStickReturned);
        connect(m_mediaController, &MediaController::stickGone, this, &EditSessionRegistry::onStickGone);
        // A landed save may have levelled the player's import record with
        // export.pdb: the stick card's "Sync Needed" badge is asked again.
        // Not after a save that was refused: it says that nothing was
        // written, and reading m.db folds in a log a player left beside it.
        connect(this, &EditSessionRegistry::saveFinished, m_mediaController.data(),
                [media = m_mediaController.data()](const QString &, const QVariantMap &summary) {
                    const bool nothingWritten = !summary.value(QStringLiteral("error")).toString().isEmpty()
                        && summary.value(QStringLiteral("written")).toInt() == 0
                        && !summary.value(QStringLiteral("undo")).toBool();
                    if (!nothingWritten) {
                        media->refreshSyncNeeded();
                    }
                });
    }
    emit mediaControllerChanged();
}

LibraryEditSession *EditSessionRegistry::findSession(const QString &libraryId) const
{
    auto it = m_sessions.find(libraryId);
    return it == m_sessions.end() ? nullptr : it->second;
}

LibraryEditSession *EditSessionRegistry::ensureSession(const QString &libraryId, const QString &stickLabel)
{
    if (LibraryEditSession *existing = findSession(libraryId)) {
        // A controller may have created the session before the page's
        // host, which is the one that knows the label.
        if (existing->stickLabel().isEmpty() && !stickLabel.isEmpty()) {
            existing->setStickLabel(stickLabel);
        }
        return existing;
    }
    QString mountPoint;
    if (m_mediaController) {
        if (auto stick = m_mediaController->stickForLibraryId(libraryId); stick && stick->mounted) {
            mountPoint = QString::fromStdString(stick->mountPoint);
        }
    }
    auto *session = new LibraryEditSession(this, libraryId, stickLabel, mountPoint);
    QQmlEngine::setObjectOwnership(session, QQmlEngine::CppOwnership);
    connect(session, &LibraryEditSession::stateChanged, this, &EditSessionRegistry::stateChanged);
    connect(session, &LibraryEditSession::pendingChanged, this, &EditSessionRegistry::stateChanged);
    connect(session, &LibraryEditSession::saveFinished, this,
            [this, libraryId](const QVariantMap &summary) { emit saveFinished(libraryId, summary); });
    m_sessions.emplace(libraryId, session);
    emit sessionsChanged();
    return session;
}

LibraryEditSession *EditSessionRegistry::openSession(const QString &libraryId, const QString &stickLabel,
                                                     const QString &rekordboxPath, const QString &enginePath)
{
    if (libraryId.isEmpty()) {
        return nullptr;
    }
    dropIfOfACopy(libraryId);
    LibraryEditSession *session = ensureSession(libraryId, stickLabel);
    session->setLibraryPaths(rekordboxPath, enginePath);
    session->addRef();
    notePages(session->stickRootOnDisk());
    return session;
}

void EditSessionRegistry::closeSession(const QString &libraryId)
{
    LibraryEditSession *session = findSession(libraryId);
    if (!session) {
        return;
    }
    session->release();
    notePages(session->stickRootOnDisk());
    dropIfIdle(session);
}

void EditSessionRegistry::dropIfIdle(LibraryEditSession *session)
{
    const QString libraryId = session->libraryId();
    // An idle, unreferenced, unlocked session is just memory: drop it so
    // a later open starts fresh. One that is dirty, writing or still
    // holding the lock stays (the stick-removed flow relies on that).
    if (session->refs() == 0 && !session->dirty() && !session->writing() && !session->lockHeld()
        && session != m_stickRemovedSession) {
        const std::string stickRoot = session->stickRootOnDisk();
        m_sessions.erase(libraryId);
        notePages(stickRoot);
        session->deleteLater();
        emit sessionsChanged();
        emit stateChanged();
    }
}

void EditSessionRegistry::notePages(const std::string &stickRoot)
{
    int sessions = 0;
    int opened = 0;
    for (const auto &[id, session] : m_sessions) {
        if (application::samePath(session->stickRootOnDisk(), stickRoot)) {
            ++sessions;
            opened += session->refs();
        }
    }
    // Library Health's list reads a stick and has no session of its own: it
    // still shows what it read when one of its checks is closed.
    const auto listed = static_cast<int>(
        std::count_if(m_pageSticks.begin(), m_pageSticks.end(), [&](const PageStick &page) {
            return application::samePath(page.root.toStdString(), stickRoot);
        }));
    StickReadMarks::instance().setPages(stickRoot, std::max(opened, listed));
    if (sessions == 0 && listed == 0) {
        // Nothing shows this library any more: the next page's reads say
        // what it is compared with.
        StickReadMarks::instance().forget(stickRoot);
    }
}

LibraryEditSession *EditSessionRegistry::sessionFor(const QString &libraryId, const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        return nullptr;
    }
    for (const PageStick &opened : m_pageSticks) {
        if (swapped(opened) && libraryIdForPath(opened.root) == libraryId) {
            qWarning("No changes for the stick at %s: a page is open for the one that was there before.",
                     qUtf8Printable(opened.root));
            return nullptr;
        }
    }
    dropIfOfACopy(libraryId);
    return ensureSession(libraryId, stickLabel);
}

void EditSessionRegistry::dropIfOfACopy(const QString &libraryId)
{
    LibraryEditSession *session = findSession(libraryId);
    if (session && session->refs() == 0 && session->anotherStickThere()) {
        dropIfIdle(session);
    }
}

bool EditSessionRegistry::hasSession(const QString &libraryId) const
{
    return findSession(libraryId) != nullptr;
}

bool EditSessionRegistry::isReadOnlyLibrary(const QString &libraryId) const
{
    if (m_mediaController) {
        if (const auto stick = m_mediaController->stickForLibraryId(libraryId)) {
            return stick->isBrowsedBackup;
        }
    }
    // No row for this library -- the list has not refreshed yet, the row
    // was dropped, or there is no media controller at all. Fall back to
    // what is on disk, which is what stage() has always asked. Without
    // this the two disagree: a staged edit is refused while a direct
    // write into the same cache proceeds.
    if (const auto it = m_sessions.find(libraryId); it != m_sessions.end() && it->second) {
        return it->second->editsBrowsedBackup();
    }
    return false;
}

void EditSessionRegistry::reportReadOnlyRefusal(const QString &libraryId, const QString &label)
{
    // The label is often empty: a controller may create the session
    // before the page that knows the stick's name. Resolved here so no
    // caller can render '"" is a stick backup being browsed'.
    QString name = label;
    if (name.isEmpty() && m_mediaController) {
        if (const auto stick = m_mediaController->stickForLibraryId(libraryId)) {
            name = QString::fromStdString(stick->label);
        }
    }
    if (name.isEmpty()) {
        name = libraryId;
    }
    emit directWriteRefused(libraryId,
                            QString::fromStdString(infrastructure::local::browsedBackupRefusal(name.toStdString())));
}

QString EditSessionRegistry::mountPointForPath(const QString &anyLibraryPath) const
{
    if (anyLibraryPath.isEmpty()) {
        return {};
    }
    fs::path p = pathFromQString(anyLibraryPath);
    std::string name = pathToUtf8(p.filename());
    // A catalog folder ("PIONEER", "Engine Library") sits directly under
    // the stick root; anything else is taken to be the root itself.
    if (name == "PIONEER" || name == "Engine Library") {
        return pathToQString(p.parent_path());
    }
    return anyLibraryPath;
}

QString EditSessionRegistry::libraryIdForPath(const QString &anyLibraryPath)
{
    QString mountPoint = mountPointForPath(anyLibraryPath);
    if (mountPoint.isEmpty()) {
        return {};
    }
    if (m_mediaController) {
        QString id = m_mediaController->libraryIdForMountPoint(mountPoint);
        if (!id.isEmpty()) {
            return id;
        }
    }
    // No media controller (tests) or a mount point it never saw: the same
    // filesystem-UUID-else-label+size rule, read straight from the mount.
    std::string label = pathToUtf8(pathFromQString(mountPoint).filename());
    auto info = infrastructure::system::readStickHardwareInfo(mountPoint.toStdString(), label);
    return QString::fromStdString(info.stickIdentifier);
}

void EditSessionRegistry::setStickIdentityProbeForTesting(StickIdentityProbe probe)
{
    stickIdentityProbe() = std::move(probe);
}

application::StickIdentity EditSessionRegistry::stickIdentityAt(const QString &stickRoot) const
{
    if (stickRoot.isEmpty()) {
        return {};
    }
    if (const auto &probe = stickIdentityProbe()) {
        return probe(stickRoot);
    }
    if (!m_mediaController) {
        return {};
    }
    return m_mediaController->lastKnownIdentity(stickRoot.toStdString()).value_or(application::StickIdentity{});
}

application::StickIdentity EditSessionRegistry::freshStickIdentityAt(const QString &stickRoot)
{
    if (stickRoot.isEmpty()) {
        return {};
    }
    if (const auto &probe = stickIdentityProbe()) {
        return probe(stickRoot);
    }
    const auto sticks = infrastructure::media::createRemovableMediaLocator()->detect();
    const std::string root = stickRoot.toStdString();
    // The exact spelling first, as in MediaController::lastKnownIdentity().
    for (const bool exact : {true, false}) {
        for (const application::DetectedStick &stick : sticks) {
            if (stick.mounted && (exact ? stick.mountPoint == root : application::samePath(stick.mountPoint, root))) {
                return stick.identity;
            }
        }
    }
    return {};
}

void EditSessionRegistry::setOpenPages(const QVariantList &pages)
{
    std::vector<PageStick> now;
    for (const QVariant &listed : pages) {
        const QVariantMap entry = listed.toMap();
        auto *page = entry.value(QStringLiteral("page")).value<QObject *>();
        const QString root = mountPointForPath(entry.value(QStringLiteral("path")).toString());
        if (!page || root.isEmpty()) {
            continue;
        }
        const auto isThis = [&](const PageStick &noted) { return noted.page == page && noted.root == root; };
        if (std::any_of(now.begin(), now.end(), isThis)) {
            continue;  // the other half of the same stick
        }
        const auto noted = std::find_if(m_pageSticks.begin(), m_pageSticks.end(), isThis);
        // Without a number there is nothing to hold it to: asked again.
        // One that was formatted is asked again once it has its new number.
        if (noted != m_pageSticks.end() && noted->stick.hasNumber()
            && !(noted->formatted && !swapped(*noted) && noted->stick.isAnotherThan(stickIdentityAt(root)))) {
            now.push_back(*noted);
            continue;
        }
        now.push_back({page, root, entry.value(QStringLiteral("label")).toString(), stickIdentityAt(root)});
    }
    std::set<std::string> roots;
    for (const std::vector<PageStick> *list : {&m_pageSticks, &now}) {
        for (const PageStick &page : *list) {
            roots.insert(page.root.toStdString());
        }
    }
    m_pageSticks = std::move(now);
    for (const std::string &root : roots) {
        notePages(root);
    }
}

bool EditSessionRegistry::swapped(const PageStick &opened) const
{
    if (!opened.page) {
        return false;
    }
    const application::StickIdentity there = stickIdentityAt(opened.root);
    if (opened.formatted) {
        // The format gave it a new volume number: only its USB serial, where
        // it has one, still tells it from another stick.
        return !opened.stick.hardwareSerial.empty() && !there.hardwareSerial.empty()
               && opened.stick.hardwareSerial != there.hardwareSerial;
    }
    return opened.stick.isAnotherThan(there);
}

void EditSessionRegistry::driveFormatted(const application::StickIdentity &was)
{
    for (PageStick &opened : m_pageSticks) {
        if (opened.stick.hasNumber() && !opened.stick.isAnotherThan(was) && !opened.stick.isInDoubtAgainst(was)) {
            opened.formatted = true;
        }
    }
}

bool EditSessionRegistry::anotherStickAt(const QString &anyLibraryPath) const
{
    const std::string root = mountPointForPath(anyLibraryPath).toStdString();
    return !root.empty() && std::any_of(m_pageSticks.begin(), m_pageSticks.end(), [&](const PageStick &opened) {
        return application::samePath(opened.root.toStdString(), root) && swapped(opened);
    });
}

QVariantMap EditSessionRegistry::swappedStick() const
{
    for (const PageStick &opened : m_pageSticks) {
        if (swapped(opened)) {
            return {{QStringLiteral("label"), opened.label}};
        }
    }
    return {};
}

bool EditSessionRegistry::isLockedByOther(const QString &libraryId)
{
    auto probe = m_store->probe(libraryId.toStdString(), m_instanceId);
    return probe.status == application::EditLockStatus::HeldByOther;
}

QVariantMap EditSessionRegistry::holderToVariant(const std::optional<application::LibraryEditLock> &holder)
{
    QVariantMap map;
    if (!holder) {
        return map;
    }
    map["instanceId"] = QString::fromStdString(holder->instanceId);
    map["hostname"] = QString::fromStdString(holder->hostname);
    map["pid"] = static_cast<qlonglong>(holder->pid);
    map["stickLabel"] = QString::fromStdString(holder->stickLabel);
    map["mountPoint"] = QString::fromStdString(holder->mountPoint);
    map["startedAtUtc"] = QString::fromStdString(holder->startedAtUtc);
    return map;
}

QVariantMap EditSessionRegistry::lockHolder(const QString &libraryId)
{
    auto probe = m_store->probe(libraryId.toStdString(), m_instanceId);
    return holderToVariant(probe.holder);
}

void EditSessionRegistry::removeLock(const QString &libraryId)
{
    m_store->forceRemove(libraryId.toStdString());
    refreshLocks();
}

application::LibraryEditLock EditSessionRegistry::lockTemplate(const QString &libraryId, const QString &stickLabel,
                                                               const QString &mountPoint) const
{
    application::LibraryEditLock lock;
    lock.libraryId = libraryId.toStdString();
    lock.instanceId = m_instanceId;
    lock.hostname = m_hostName;
    lock.stickLabel = stickLabel.toStdString();
    lock.mountPoint = mountPoint.toStdString();
    lock.pid = infrastructure::system::currentPid();
    lock.processStartId = infrastructure::system::currentProcessStartId();
    return lock;
}

bool EditSessionRegistry::tryEnterDirectWrite(const QString &libraryId, const QString &stickLabel)
{
    return !enterDirectWrite(libraryId, stickLabel).has_value();
}

std::optional<EditSessionRegistry::Refusal> EditSessionRegistry::enterDirectWrite(const QString &libraryId,
                                                                                  const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        return std::nullopt;  // nothing to lock against (a blank drive)
    }
    if (isReadOnlyLibrary(libraryId)) {
        reportReadOnlyRefusal(libraryId, stickLabel);
        return Refusal{Refusal::Kind::ReadOnly, {}};
    }
    LibraryEditSession *session = findSession(libraryId);
    bool ownsAlready = (session && session->lockHeld()) || m_directWrites[libraryId] > 0;
    if (!ownsAlready) {
        QString mountPoint;
        if (session) {
            mountPoint = session->mountPoint();
        }
        if (!m_store->tryAcquire(lockTemplate(libraryId, stickLabel, mountPoint))) {
            return Refusal{Refusal::Kind::Locked, lockHolder(libraryId)};
        }
    }
    ++m_directWrites[libraryId];
    emit stateChanged();
    return std::nullopt;
}

void EditSessionRegistry::leaveDirectWrite(const QString &libraryId)
{
    auto it = m_directWrites.find(libraryId);
    if (it == m_directWrites.end() || it->second == 0) {
        return;
    }
    if (--it->second == 0) {
        LibraryEditSession *session = findSession(libraryId);
        if (!(session && session->lockHeld())) {
            m_store->release(libraryId.toStdString(), m_instanceId);
        }
    }
    emit stateChanged();
}

void EditSessionRegistry::refreshLocks()
{
    QStringList locked;
    for (const auto &lock : m_store->listAll()) {
        auto probe = m_store->probe(lock.libraryId, m_instanceId);
        switch (probe.status) {
        case application::EditLockStatus::HeldByOther:
            locked << QString::fromStdString(lock.libraryId);
            break;
        case application::EditLockStatus::Stale:
            m_store->forceRemove(lock.libraryId);  // provably dead owner: tidy up
            break;
        default:
            break;
        }
    }
    locked.sort();
    if (locked != m_lockedByOther) {
        m_lockedByOther = locked;
        emit locksChanged();
    }
}

void EditSessionRegistry::saveAll()
{
    for (auto &[id, session] : m_sessions) {
        if (session->dirty() && !session->writing()) {
            session->save();
        }
    }
}

void EditSessionRegistry::discardAll()
{
    for (auto &[id, session] : m_sessions) {
        if (session->dirty()) {
            session->discard();
        }
    }
}

void EditSessionRegistry::sessionStateChanged()
{
    emit stateChanged();
}

void EditSessionRegistry::onStickRemoved(const QString &libraryId, const QString &label)
{
    Q_UNUSED(label);
    LibraryEditSession *session = findSession(libraryId);
    if (!session || !(session->lockHeld() || session->dirty() || session->writing())) {
        return;
    }
    session->setStickPresent(false, QString());
    if (m_stickRemovedSession != session) {
        m_stickRemovedSession = session;
        emit stickRemovedSessionChanged();
    }
}

// Before stickRemoved(), with the stick still in the list: another one may
// be at this place next, and must not be measured against this one's files.
void EditSessionRegistry::onStickGone(const QString &stickRoot)
{
    const std::string root = stickRoot.toStdString();
    const auto marks = StickReadMarks::instance().of(root);
    const QString libraryId = m_mediaController ? m_mediaController->libraryIdForMountPoint(stickRoot) : QString();
    StickReadMarks::instance().forget(root);
    if (libraryId.isEmpty() || marks->empty()) {
        return;
    }
    ++m_comparison[libraryId];
    m_away[libraryId] = {marks, m_stickAwayExpected};
}

std::shared_ptr<const ReadMarks> EditSessionRegistry::marksAway(const QString &libraryId) const
{
    const auto away = m_away.find(libraryId);
    return away == m_away.end() ? std::make_shared<const ReadMarks>() : away->second.marks;
}

void EditSessionRegistry::setStickAwayExpected(bool value)
{
    if (m_stickAwayExpected != value) {
        m_stickAwayExpected = value;
        emit stickAwayExpectedChanged();
    }
}

void EditSessionRegistry::compareReturnedStick(const QString &libraryId)
{
    const auto away = m_away.find(libraryId);
    const auto stick = m_mediaController ? m_mediaController->stickForLibraryId(libraryId) : std::nullopt;
    if (away == m_away.end() || !stick || !stick->mounted) {
        return;
    }
    const std::shared_ptr<const ReadMarks> marks = away->second.marks;
    const bool repaired = away->second.repaired;
    m_away.erase(away);
    const std::string root = stick->mountPoint;
    // At once, for a change staged before the answer is there.
    StickReadMarks::instance().putBack(root, *marks);
    const int comparison = ++m_comparison[libraryId];
    // In the background: thousands of files on a stick just plugged in.
    auto *watcher = new QFutureWatcher<StickChange>(this);
    connect(watcher, &QFutureWatcher<StickChange>::finished, this, [this, watcher, libraryId, root, comparison, repaired] {
        watcher->deleteLater();
        const StickChange change = takeResult(*watcher);
        if (change.any() && m_comparison[libraryId] == comparison) {
            reportChangedStick(libraryId, QString::fromStdString(root), change, repaired);
        }
    });
    watcher->setFuture(QtConcurrent::run([marks, root] {
        StickChange change;
        if (RunningReads::instance().enterUnlessEnding()) {
            try {
                change = changeSince(*marks, pathFromUtf8(root));
            } catch (const std::exception &e) {
                // Not told now: a save compares again.
                qWarning("Could not compare the stick with what was read from it: %s", e.what());
            }
            RunningReads::instance().leave();
        }
        return change;
    }));
}

void EditSessionRegistry::stickSavedTo(const QString &libraryId)
{
    ++m_comparison[libraryId];
    m_away.erase(libraryId);
}

void EditSessionRegistry::reportChangedStick(const QString &libraryId, const QString &stickRoot, const StickChange &change,
                                             bool repaired)
{
    const auto known = std::find_if(m_changedSticks.begin(), m_changedSticks.end(),
                                    [&](const ChangedStick &changed) { return changed.libraryId == libraryId; });
    if (known != m_changedSticks.end()) {
        *known = {libraryId, stickRoot, change, repaired};
    } else {
        m_changedSticks.push_back({libraryId, stickRoot, change, repaired});
    }
    emit changedStickChanged();
}

QVariantMap EditSessionRegistry::changedStick() const
{
    if (m_changedSticks.empty()) {
        return {};
    }
    const ChangedStick &changed = m_changedSticks.front();
    const LibraryEditSession *session = findSession(changed.libraryId);
    QString label = session ? session->stickLabel() : QString();
    if (label.isEmpty() && m_mediaController) {
        if (const auto stick = m_mediaController->stickForLibraryId(changed.libraryId)) {
            label = QString::fromStdString(stick->label);
        }
    }
    return {{QStringLiteral("libraryId"), changed.libraryId},
            {QStringLiteral("label"), label},
            {QStringLiteral("what"), describe(changed.change)},
            {QStringLiteral("repaired"), changed.repaired},
            {QStringLiteral("pending"), session ? session->pendingCount() : 0}};
}

void EditSessionRegistry::dropChangedStick()
{
    if (m_changedSticks.empty()) {
        return;
    }
    const ChangedStick changed = m_changedSticks.front();
    m_changedSticks.erase(m_changedSticks.begin());
    if (LibraryEditSession *session = findSession(changed.libraryId)) {
        session->discard();
    }
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(changed.stickRoot.toStdString());
    StickReadMarks::instance().forget(changed.stickRoot.toStdString());
    emit changedStickChanged();
}

void EditSessionRegistry::keepChangedStick()
{
    if (m_changedSticks.empty()) {
        return;
    }
    m_changedSticks.erase(m_changedSticks.begin());
    emit changedStickChanged();
}

QString EditSessionRegistry::describe(const StickChange &change)
{
    QStringList parts;
    if (change.rekordbox) {
        parts << QStringLiteral("the rekordbox library");
    }
    if (change.oneLibrary) {
        parts << QStringLiteral("OneLibrary");
    }
    if (change.engine) {
        parts << QStringLiteral("the Engine DJ library");
    }
    if (change.analysedTracks > 0) {
        parts << (change.analysedTracks == 1 ? QStringLiteral("the cue points or beat grid of 1 track")
                                             : QStringLiteral("the cue points or beat grids of %1 tracks")
                                                   .arg(change.analysedTracks));
    }
    const bool one = parts.size() == 1 && change.analysedTracks == 0;
    const QString last = parts.isEmpty() ? QString() : parts.takeLast();
    const QString all = parts.isEmpty() ? last : parts.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last;
    return all + (one ? QStringLiteral(" has") : QStringLiteral(" have"))
        + QStringLiteral(" changed on the stick since Seabass read it");
}

void EditSessionRegistry::onStickReturned(const QString &libraryId, const QString &identityStrength)
{
    compareReturnedStick(libraryId);
    LibraryEditSession *session = findSession(libraryId);
    if (!session) {
        return;
    }
    session->setStickPresent(true, identityStrength);
}

void EditSessionRegistry::setQuitAfterSave(bool value)
{
    if (m_quitAfterSave == value) {
        return;
    }
    m_quitAfterSave = value;
    emit quitAfterSaveChanged();
}

void EditSessionRegistry::acknowledgeStickReturned()
{
    if (!m_stickRemovedSession) {
        return;
    }
    m_stickRemovedSession = nullptr;
    emit stickRemovedSessionChanged();
}

}  // namespace seabass::gui
