// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_root.hpp"
#include "gui/edit/edit_session_registry.hpp"

#include "gui/edit/failed_flushes.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "application/path_key.hpp"

#include <QDateTime>
#include <QDir>
#include <QStorageInfo>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <filesystem>

#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/write_places.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "gui/media_controller.hpp"
#include "gui/stick_events.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"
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
}

EditSessionRegistry *EditSessionRegistry::instance()
{
    static EditSessionRegistry registry;
    // The stick cards read unfinished restores again after every write.
    static const bool listening = [] {
        UnfinishedRestoreStore::setChangeListener([] { registry.noteUnfinishedRestoresChanged(); });
        FailedFlushStore::setChangeListener([] { registry.noteUnfinishedRestoresChanged(); });
        connect(&StickEvents::instance(), &StickEvents::stickGone, &registry,
                [](const QString &mountPoint) { FailedFlushStore().stickGone(mountPoint); });
        return true;
    }();
    (void)listening;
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
      m_hostName(infrastructure::system::hostName()),
      m_openPageRows(new OpenPageRows(this))
{
    connect(m_openPageRows, &OpenPageRows::changed, this, &EditSessionRegistry::oldRowsChanged);
    m_heartbeat.setInterval(HeartbeatIntervalMs);
    connect(&m_heartbeat, &QTimer::timeout, this, [this]() {
        for (auto &[id, session] : m_sessions) {
            session->heartbeat();
        }
        for (auto &[id, holds] : m_directHolds) {
            if (holds.any()) {
                m_store->heartbeat(id.toStdString(), m_instanceId);
            }
        }
    });
    m_heartbeat.start();
    connect(this, &EditSessionRegistry::stateChanged, this, &EditSessionRegistry::forgetReadsOfWritten);
}

void EditSessionRegistry::forgetReadsOfWritten()
{
    const QStringList places = writePlaces();
    const int running = writesRunning();
    QStringList ended;
    for (const QString &place : std::as_const(m_placesWritten)) {
        if (!places.contains(place)) {
            ended.append(place);
        }
    }
    // One of two writes to the same place ended, or the next one began.
    if (ended.isEmpty() && running < m_writesSeen) {
        ended = m_placesWritten;
    }
    m_placesWritten = places;
    m_writesSeen = running;
    if (!ended.isEmpty()) {
        infrastructure::StickReadSnapshots::instance().forget(
            [&ended](const std::string &database) { return writePlacesCover(ended, QString::fromStdString(database)); });
    }
}

EditSessionRegistry::~EditSessionRegistry()
{
    // The one in instance() goes at exit, after every static made later
    // than it: StickReadSnapshots, made at the first stateChanged, is
    // gone by then, and a session releasing its lock below would have the
    // lambda in the constructor lock its destroyed mutex, which libc++
    // reports as "mutex lock failed" and, in a destructor, terminates
    // (#188). Nothing is told about the state of a registry going away.
    disconnect(this, nullptr, nullptr, nullptr);
    if (m_mediaController) {
        m_mediaController->setEjectGuard({});
    }
    for (auto &[id, holds] : m_directHolds) {
        if (holds.any()) {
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

bool EditSessionRegistry::onlyWaitingToPutBack() const
{
    const bool directWrite = std::any_of(m_directHolds.begin(), m_directHolds.end(),
                                         [](const auto &holds) {
                                             return holds.second.writes > 0 && holds.second.purpose != QLatin1String("backup");
                                         });
    return !directWrite && anyWriting() && std::all_of(m_sessions.begin(), m_sessions.end(), [](const auto &session) {
        return session.second->writing() ? session.second->waitingToPutBack() : !session.second->dirty();
    });
}

namespace
{

// A full stick backup's hold (#342): ExclusiveOfWrites, beside readers,
// and it never writes the library, only reads the stick for its archive.
// Not a write for anyWriting and writesRunning, so playback, waveforms
// and the window do not wait for a backup that can take an hour.
bool countsAsWrite(const QString &purpose)
{
    // Neither reading a stick for its backup nor writing that backup's
    // archive onto another stick writes a library (#371).
    return purpose != QLatin1String("backup") && purpose != QLatin1String("backup-archive");
}

}  // namespace

bool EditSessionRegistry::anySaveOwed() const
{
    return std::any_of(m_sessions.begin(), m_sessions.end(), [](const auto &entry) { return entry.second->saveOwed(); });
}

bool EditSessionRegistry::anyWriting() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->writing()) {
            return true;
        }
    }
    for (const auto &[id, holds] : m_directHolds) {
        if (holds.writes > 0 && countsAsWrite(holds.purpose)) {
            return true;
        }
    }
    return false;
}

int EditSessionRegistry::writesRunning() const
{
    int running = 0;
    for (const auto &[id, session] : m_sessions) {
        running += session->writing() ? 1 : 0;
    }
    for (const auto &[id, holds] : m_directHolds) {
        running += countsAsWrite(holds.purpose) ? holds.writes : 0;
    }
    return running;
}

QStringList EditSessionRegistry::writePlaces() const
{
    QStringList places;
    const auto add = [&places](const QString &place) {
        if (!places.contains(place)) {
            places.append(place);
        }
    };
    // A save writes its own stick. A session that names neither its stick
    // nor where it is mounted holds every reader, as before.
    for (const auto &[id, session] : m_sessions) {
        if (!session->writing()) {
            continue;
        }
        const QString root = session->stickRoot();
        const QString mount = session->mountPoint();
        if (root.isEmpty() && mount.isEmpty()) {
            add(QString());
            continue;
        }
        if (!root.isEmpty()) {
            add(root);
        }
        if (!mount.isEmpty()) {
            add(mount);
        }
    }
    for (const auto &[id, holds] : m_directHolds) {
        if (holds.writes <= 0 || !countsAsWrite(holds.purpose)) {
            continue;
        }
        if (holds.purpose == QLatin1String("restore")) {
            add(holds.jobRoot);  // empty only if a restore named no target: then everywhere
        } else if (holds.purpose == QLatin1String("restore-source")) {
            // The stick the backup is read from: a write only where the
            // restore writes it (the archive on its own library's stick).
            // Read only, or on the computer, it holds nobody's reads.
            if (holds.jobWritesStick) {
                add(holds.jobRoot);
            }
        } else {
            // A direct write that names no stick: every reader waits, as
            // with anyWriting.
            add(QString());
        }
    }
    // A restore to a blank drive takes no lock, so only the gate knows of
    // it; the drive is being written all the same.
    if (const auto job = infrastructure::StickJobGate::instance().firstJob(); job && job->second.purpose == "restore") {
        add(QString::fromUtf8(job->first.c_str()));
    }
    return places;
}

bool EditSessionRegistry::writingAt(const QString &path) const
{
    return writePlacesCover(writePlaces(), path);
}

QStringList EditSessionRegistry::readRefusedPlaces() const
{
    QStringList places;
    for (const std::string &root : infrastructure::StickJobGate::instance().readRefusedRoots()) {
        places.append(QString::fromUtf8(root.c_str()));
    }
    return places;
}

QString EditSessionRegistry::readRefusal(const QString &path, const QString &action) const
{
    if (path.isEmpty()) {
        return {};
    }
    const auto root = infrastructure::StickJobGate::instance().readRefusedRoot(pathFromQString(path));
    if (!root) {
        return {};
    }
    const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(path));
    return jobRefusalSentence(job ? QString::fromStdString(job->purpose) : QStringLiteral("restore"),
                              jobStickName(QString::fromUtf8(root->c_str())), action);
}

bool EditSessionRegistry::stickJobRunning() const
{
    return infrastructure::StickJobGate::instance().firstJob().has_value();
}

QString EditSessionRegistry::jobStickName(const QString &mountPoint) const
{
    const std::string mount = mountPoint.toStdString();
    QString name;
    for (const auto &[id, holds] : m_directHolds) {
        if (holds.writes > 0 && !holds.purpose.isEmpty() && application::samePath(holds.jobRoot.toStdString(), mount)) {
            name = stickNameFor(id, holds.jobLabel);
            break;
        }
    }
    if (name.isEmpty() && m_mediaController) {
        name = stickNameFor(m_mediaController->libraryIdForMountPoint(mountPoint), QString());
    }
    if (name.isEmpty()) {
        name = pathToQString(pathFromQString(mountPoint).filename());
    }
    if (name.isEmpty()) {
        name = QStringLiteral("this stick");
    }
    return name;
}

QString EditSessionRegistry::runningStickJobSentence() const
{
    const auto job = infrastructure::StickJobGate::instance().firstJob();
    if (!job) {
        return {};
    }
    const QString root = QString::fromUtf8(job->first.c_str());
    return jobSentence(QString::fromStdString(job->second.purpose), jobStickName(root));
}

QString EditSessionRegistry::stickJobStartRefusal() const
{
    const QString running = runningStickJobSentence();
    if (running.isEmpty()) {
        return {};
    }
    return QStringLiteral("Not started: ") + running
        + QStringLiteral(" One backup or restore runs at a time. Start this one when that one is done.");
}

std::optional<QString> EditSessionRegistry::refuseSecondStickJob(const QString &libraryId)
{
    const QString refusal = stickJobStartRefusal();
    if (refusal.isEmpty()) {
        return std::nullopt;
    }
    emit directWriteRefused(libraryId, refusal, QStringLiteral("oneAtATime"));
    return refusal;
}

QString EditSessionRegistry::importStartRefusal(const QString &purpose, const QString &root,
                                                const QString &libraryId, const QString &stickLabel) const
{
    if (root.isEmpty() || !infrastructure::track_import::StickImportMarks::instance().importingAt(pathFromQString(root))) {
        return {};
    }
    QString name = libraryId.isEmpty() ? stickLabel : stickNameFor(libraryId, stickLabel);
    if (name.isEmpty()) {
        name = jobStickName(root);
    }
    if (purpose == QLatin1String("restore")) {
        return QStringLiteral("Not started: Seabass is importing tracks to %1. Restore when the import is done, or "
                              "cancel it.")
            .arg(name);
    }
    return QStringLiteral("Not started: Seabass is importing tracks to %1. Back up when the import is done, or cancel "
                          "it.")
        .arg(name);
}

QString EditSessionRegistry::holdingActivity() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->lockHeld() || session->dirty()) {
            return QStringLiteral("staged");
        }
    }
    // A backup too (no write for anyWriting, #342): the guard still
    // warns about DJ software while one runs.
    if (anyWriting() || stickJobRunning()) {
        return QStringLiteral("operation");
    }
    return {};
}

QVariantList EditSessionRegistry::dirtySessions() const
{
    QVariantList out;
    for (const auto &[id, session] : m_sessions) {
        if (session->dirty()) {
            out.append(QVariantMap{{QStringLiteral("libraryId"), id},
                                   {QStringLiteral("stickLabel"), session->stickLabel()},
                                   {QStringLiteral("owedSaveDropped"), session->owedSaveDropped()}});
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

bool EditSessionRegistry::carryOnBeforeSave() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->dirty() && session->saveFinishesInterruptedFirst()) {
            return true;
        }
    }
    return false;
}

QStringList EditSessionRegistry::carryOnUnknownFiles() const
{
    QStringList files;
    for (const auto &[id, session] : m_sessions) {
        if (session->dirty() && session->saveFinishesInterruptedFirst()) {
            for (const QString &file : session->carryOnUnknownFiles()) {
                if (!files.contains(file)) {
                    files << file;
                }
            }
        }
    }
    return files;
}

QString EditSessionRegistry::ejectRefusal(const QString &mountPoint) const
{
    const std::string mount = mountPoint.toStdString();
    // A backup or a restore reads or writes the whole stick (#402): pulled
    // away from under it, the backup is cut short or the stick left half
    // restored. Its hold put the stick in StickJobGate, a blank drive with
    // no library too; the hold of its library, when it has one, names it.
    // The one wording (#342): what the Eject button says on hover.
    // A copy's hold says it below, under the name the copy knows the stick by.
    const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(mountPoint));
    if (job && job->purpose != "clone") {
        return jobRefusalSentence(QString::fromStdString(job->purpose), jobStickName(mountPoint),
                                  QStringLiteral("eject"));
    }
    for (const auto &[id, session] : m_sessions) {
        if (!session->writing()) {
            continue;
        }
        if (!application::samePath(session->stickRoot().toStdString(), mount)
            && !application::samePath(session->mountPoint().toStdString(), mount)) {
            continue;
        }
        const QString label = session->stickLabel();
        const QString name = label.isEmpty() ? QStringLiteral("The stick") : QStringLiteral("USB Stick ") + label;
        if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
            return QStringLiteral("%1 is not ejected: Seabass is %2 it. Eject it when it is done, or press Cancel on "
                                  "the bar at the bottom of the window first.")
                .arg(name, doing);
        }
        if (session->writingPassively()) {
            return QStringLiteral("%1 is not ejected: Seabass is copying tracks to it. Eject it when the copy is "
                                  "done, or cancel the copy first.")
                .arg(name);
        }
        return QStringLiteral("%1 is not ejected: Seabass is saving changes to it. Eject it when the save is done, "
                              "or cancel the save first.")
            .arg(name);
    }
    // Every other hold on a library of this stick (#371): a clone, a speed
    // test, a recording being kept, a format, a repair. Found by where the
    // hold writes or reads; a hold that named no place, by the library the
    // stick list has at this mount point. A place that is not on this stick
    // wins over the id: twin sticks after an exact clone share one id.
    // Places are compared as written (pathIsAtOrUnder is lexical), which
    // holds since every root comes from the same mount list.
    const QString mountedId = m_mediaController ? m_mediaController->libraryIdForMountPoint(mountPoint) : QString();
    // The device the stick at this mount point is on, for a hold that names
    // its drive by device (a format: the whole disk, "/dev/sdb" for
    // "/dev/sdb1").
    QString device;
    if (m_mediaController) {
        for (const application::DetectedStick &stick : m_mediaController->sticksModel()->sticks()) {
            if (!stick.mountPoint.empty() && application::samePath(stick.mountPoint, mount)) {
                device = QString::fromStdString(stick.devicePath);
                break;
            }
        }
    }
    const auto onThisStick = [&](const QStringList &places, const QString &id) {
        if (places.isEmpty()) {
            return !mountedId.isEmpty() && id == mountedId;
        }
        return std::any_of(places.begin(), places.end(), [&](const QString &place) {
            if (place.isEmpty()) {
                return false;
            }
            // The device itself, or a partition of it: "/dev/sdb1",
            // "/dev/nvme0n1p1", "/dev/disk4s1".
            if (!device.isEmpty() && (device == place
                                      || (device.startsWith(place) && device.size() > place.size()
                                          && (device.at(place.size()).isDigit() || device.at(place.size()) == u'p'
                                              || device.at(place.size()) == u's')))) {
                return true;
            }
            return application::pathIsAtOrUnder(place.toStdString(), mount);
        });
    };
    for (const auto &note : m_looseNotes) {
        if (onThisStick(note.places, QString())) {
            const QString name = note.label.isEmpty() ? jobStickName(mountPoint) : note.label;
            return holdEjectSentence(note.activity, name);
        }
    }
    for (const auto &[id, holds] : m_directHolds) {
        if (!holds.any()) {
            continue;
        }
        const auto say = [&](const QString &activity, const QString &label) {
            const QString name = stickNameFor(id, label.isEmpty() ? holds.jobLabel : label);
            const QString shown = name.isEmpty() ? QStringLiteral("this stick") : name;
            return holds.purpose.isEmpty() ? holdEjectSentence(activity, shown)
                                           : jobRefusalSentence(holds.purpose, shown, QStringLiteral("eject"));
        };
        // The oldest hold here first: each is still running.
        for (const auto &note : holds.notes) {
            if (onThisStick(note.places, id)) {
                return say(note.activity, note.label);
            }
        }
        if (holds.notes.empty() && onThisStick({}, id)) {
            return say(QString(), QString());
        }
    }
    // A copy onto a stick with no library, which no hold of one names.
    if (job) {
        return holdEjectSentence(QStringLiteral("clone"), jobStickName(mountPoint));
    }
    return {};
}

QString EditSessionRegistry::holdEjectSentence(const QString &activity, const QString &name)
{
    // A backup writing its archive to a drive noted by its places (#371):
    // as the backup's own refusal says it.
    if (isDriveJob(activity)) {
        return jobRefusalSentence(activity, name, QStringLiteral("eject"));
    }
    if (activity == QLatin1String("clone-source")) {
        return QStringLiteral("Seabass is copying %1 to another stick right now. Eject it when the copy is done, or "
                              "cancel the copy first.")
            .arg(name);
    }
    if (activity == QLatin1String("clone")) {
        return QStringLiteral("Seabass is copying a library onto %1 right now. Eject it when the copy is done, or "
                              "cancel the copy first.")
            .arg(name);
    }
    if (activity == QLatin1String("speedTest")) {
        return QStringLiteral("Seabass is measuring the speed of %1 right now. Eject it when the measurement is done, "
                              "or cancel it first.")
            .arg(name);
    }
    if (activity == QLatin1String("keepRecording")) {
        return QStringLiteral("Seabass is keeping a recording from %1 right now. Eject it when that is done, or cancel "
                              "it first.")
            .arg(name);
    }
    if (activity == QLatin1String("matching")) {
        return QStringLiteral("Seabass is listening to tracks on %1 for Matching right now. Eject it when it is done, "
                              "or cancel listening first.")
            .arg(name);
    }
    // A new library stops before its next track (EngineLibraryCreator-
    // Controller::cancelWrite), deleting recordings after the file in hand
    // (RecordingsController::cancel).
    if (activity == QLatin1String("engineLibrary")) {
        return QStringLiteral("Seabass is creating a new library on %1 right now. Eject it when that is done, or "
                              "cancel it first.")
            .arg(name);
    }
    if (activity == QLatin1String("recordings")) {
        return QStringLiteral("Seabass is deleting recordings on %1 right now. Eject it when that is done, or cancel "
                              "it first.")
            .arg(name);
    }
    // A format (one udisks Format call, FormatUsbController::format) and a
    // filesystem repair (one fsck run with no cancellation,
    // LibraryConsistencyController::repairStickFilesystem) cannot be
    // stopped: only when to eject.
    if (activity == QLatin1String("format")) {
        return QStringLiteral("Seabass is formatting %1 right now. Eject it when the format is done.").arg(name);
    }
    if (activity == QLatin1String("repair")) {
        return QStringLiteral("Seabass is checking and repairing %1 right now. Eject it when the repair is done.")
            .arg(name);
    }
    return QStringLiteral("Seabass is writing to %1 right now. Eject it when that is done, or cancel it first.")
        .arg(name);
}

int EditSessionRegistry::heldLibraries() const
{
    int held = static_cast<int>(m_looseNotes.size());
    for (const auto &[id, holds] : m_directHolds) {
        held += holds.any() ? 1 : 0;
    }
    return held;
}

quint64 EditSessionRegistry::noteHoldActivity(const QString &libraryId, const QString &activity,
                                              const QStringList &places, const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        if (places.isEmpty()) {
            return 0;
        }
        const quint64 token = ++m_nextHoldNote;
        m_looseNotes.push_back({token, activity, places, stickLabel});
        emit holdsChanged();
        return token;
    }
    const auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end() || !it->second.any()) {
        return 0;
    }
    const quint64 token = ++m_nextHoldNote;
    it->second.notes.push_back({token, activity, places, stickLabel});
    emit holdsChanged();
    return token;
}

void EditSessionRegistry::forgetHoldActivity(const QString &libraryId, quint64 token)
{
    if (token == 0) {
        return;
    }
    if (libraryId.isEmpty()) {
        m_looseNotes.erase(std::remove_if(m_looseNotes.begin(), m_looseNotes.end(),
                                          [token](const auto &note) { return note.token == token; }),
                           m_looseNotes.end());
        emit holdsChanged();
        return;
    }
    const auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end()) {
        return;
    }
    auto &notes = it->second.notes;
    notes.erase(std::remove_if(notes.begin(), notes.end(), [token](const auto &note) { return note.token == token; }),
                notes.end());
    emit holdsChanged();
}

QVariantList EditSessionRegistry::backgroundSaves() const
{
    QVariantList saves;
    for (const auto &[id, session] : m_sessions) {
        if (session->writing() && !session->runningBackgroundTag().isEmpty()) {
            saves.append(QVariant::fromValue(static_cast<QObject *>(session)));
        }
    }
    return saves;
}

QStringList EditSessionRegistry::backgroundSaveLibraryIds() const
{
    QStringList ids;
    for (const auto &[id, session] : m_sessions) {
        if (session->writing() && !session->runningBackgroundTag().isEmpty()) {
            ids << id;
        }
    }
    return ids;
}

QString EditSessionRegistry::passiveWriteCloseText() const
{
    for (const auto &[id, session] : m_sessions) {
        if (session->writing() && session->writingPassively()) {
            if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
                return QStringLiteral("Seabass is %1 %2. The window stays open until it is done. Close it then, or "
                                      "press Cancel on the bar at the bottom of the window first.")
                    .arg(doing, session->stickName());
            }
            return QStringLiteral("Seabass is copying tracks to %1. The window stays open until the copy is done. "
                                  "Close it then, or cancel the copy first.")
                .arg(session->stickName());
        }
    }
    return {};
}

namespace
{
// "cue points" for many, "cue point" for one: the rule SaveSummary.js and
// OperationSummaryDialog use.
QString unitFor(int n, const QString &unit)
{
    if (n == 1) {
        if (unit.endsWith(QLatin1String("ies"))) {
            return unit.left(unit.size() - 3) + QLatin1Char('y');
        }
        if (unit.endsWith(QLatin1Char('s'))) {
            return unit.left(unit.size() - 1);
        }
    }
    return unit;
}

QString capitalised(const QString &text)
{
    return text.isEmpty() ? text : text.at(0).toUpper() + text.mid(1);
}

// The save as a thing that runs, for "The sync on USB Stick X ...".
QString backgroundSaveNoun(const QString &tag)
{
    if (tag == QLatin1String("sync")) {
        return QStringLiteral("the sync");
    }
    if (tag == QLatin1String("rekordbox-export-sync")) {
        return QStringLiteral("the sync of the rekordbox export");
    }
    if (tag == QLatin1String("beat-grids")) {
        return QStringLiteral("the copy of beat grids and waveforms");
    }
    if (tag == QLatin1String("beat-grids-restore")) {
        return QStringLiteral("the restore of Engine's analysis");
    }
    if (tag == QLatin1String("beat-grids-reanalyse")) {
        return QStringLiteral("the change for the player to analyse again");
    }
    if (tag == QLatin1String("dedup")) {
        return QStringLiteral("the clean-up");
    }
    return QStringLiteral("the save");
}

QString withStop(QString sentence)
{
    sentence = sentence.trimmed();
    if (!sentence.isEmpty() && !sentence.endsWith(QLatin1Char('.')) && !sentence.endsWith(QLatin1Char('!'))
        && !sentence.endsWith(QLatin1Char('?'))) {
        sentence += QLatin1Char('.');
    }
    return sentence;
}
}  // namespace

QString EditSessionRegistry::backgroundSaveSummary(const QString &tag, const QString &name) const
{
    const QString doing = backgroundSaveDoing(tag);
    const QString stick = name.isEmpty() ? QStringLiteral("the stick") : name;
    return capitalised(doing.isEmpty() ? QStringLiteral("saving changes to") : doing) + QLatin1Char(' ') + stick
        + QStringLiteral(". Do not remove the stick.");
}

QString EditSessionRegistry::backgroundSaveStopping(const QString &tag) const
{
    return tag == QLatin1String("dedup") ? QStringLiteral("Stopping after this group...")
                                         : QStringLiteral("Stopping after this item...");
}

QString EditSessionRegistry::backgroundSavePage(const QString &tag) const
{
    if (tag == QLatin1String("sync")) {
        return QStringLiteral("Sync Cue Points");
    }
    if (tag == QLatin1String("rekordbox-export-sync")) {
        return QStringLiteral("Sync after rekordbox Export");
    }
    // The page's three actions: a copy, Restore Engine's Analysis and Let
    // the Player Analyse Again.
    if (tag == QLatin1String("beat-grids") || tag == QLatin1String("beat-grids-restore")
        || tag == QLatin1String("beat-grids-reanalyse")) {
        return QStringLiteral("Beat Grids & Waveforms");
    }
    if (tag == QLatin1String("dedup")) {
        return QStringLiteral("Clean Up Duplicates");
    }
    return {};
}

QString EditSessionRegistry::backgroundSaveCloseQuestion(const QString &tag, const QString &name) const
{
    const QString doing = backgroundSaveDoing(tag);
    const QString stick = name.isEmpty() ? QStringLiteral("the stick") : name;
    return QStringLiteral("Seabass is ") + (doing.isEmpty() ? QStringLiteral("saving changes to") : doing)
        + QLatin1Char(' ') + stick + QStringLiteral(". Close the window when ") + backgroundSaveNoun(tag)
        + QStringLiteral(" is done, or stop it now?");
}

QVariantList EditSessionRegistry::longBackgroundSaves() const
{
    QVariantList saves;
    for (const auto &[id, session] : m_sessions) {
        if (session->writing() && barReportsSave(session->runningBackgroundTag())) {
            saves.append(QVariant::fromValue(static_cast<QObject *>(session)));
        }
    }
    return saves;
}

bool EditSessionRegistry::barReportsSave(const QString &tag)
{
    return tag == QLatin1String("sync") || tag == QLatin1String("rekordbox-export-sync")
        || tag == QLatin1String("beat-grids") || tag == QLatin1String("beat-grids-restore")
        || tag == QLatin1String("beat-grids-reanalyse");
}

QVariantMap EditSessionRegistry::backgroundSaveResult(const QVariantMap &summary, const QString &name, bool pulled,
                                                      bool staged, bool interrupted)
{
    const QString tag = summary.value(QStringLiteral("backgroundTag")).toString();
    const QString stick = name.isEmpty() ? QStringLiteral("the stick") : name;
    const QString noun = backgroundSaveNoun(tag);
    const QString page = EditSessionRegistry::instance() ? EditSessionRegistry::instance()->backgroundSavePage(tag)
                                                         : QString();
    const int written = summary.value(QStringLiteral("written")).toInt();
    const int total = summary.value(QStringLiteral("total")).toInt();
    const int skipped = summary.value(QStringLiteral("skipped")).toInt();
    const QString unit = summary.value(QStringLiteral("unit")).toString();
    QString verb = summary.value(QStringLiteral("verb")).toString();
    if (verb.isEmpty()) {
        verb = QStringLiteral("written");
    }
    const QString error = summary.value(QStringLiteral("error")).toString();
    const QString warning = summary.value(QStringLiteral("warning")).toString();
    const QString notes = summary.value(QStringLiteral("notes")).toString();
    const bool cancelled = summary.value(QStringLiteral("cancelled")).toBool();
    const bool rolledBack = summary.value(QStringLiteral("rolledBack")).toBool();
    const int alreadyDone = summary.value(QStringLiteral("alreadyDone")).toInt();
    // The save failed and could not be rolled back (the session marks it
    // interrupted): part of it may be on the stick. Undo Last Save on the
    // page puts it back; Save writes the rest (#232).
    const QString undoOrSave = QStringLiteral(" it offers to put the stick back as it was, and Save there writes the "
                                              "rest.");
    const QString count = QString::number(written) + QLatin1Char(' ') + unitFor(written, unit) + QLatin1Char(' ') + verb;

    // The save's own error, kept beside the pull: the pull may not be what
    // stopped it (#371).
    // Not when that error is the pull itself: the line says it once.
    // The session words its pull errors with the stick's name as the
    // sentence's subject (LibraryEditSession: "USB Stick X" or "The stick"):
    // another error that only mentions something removed keeps its words.
    const bool errorIsThePull = (error.startsWith(QStringLiteral("USB Stick ")) || error.startsWith(QStringLiteral("The stick")))
        && error.contains(QStringLiteral(" was removed"));
    const QString stoppedWith = error.isEmpty() || errorIsThePull ? QString()
                                                                  : QStringLiteral(" It stopped with: ") + withStop(error);

    QString kind;
    QString text;
    if (pulled && interrupted) {
        kind = QStringLiteral("pulled");
        text = capitalised(stick) + QStringLiteral(" was removed during ") + noun
            + QStringLiteral(", partway through.") + stoppedWith
            + QStringLiteral(" Part of it may be on the stick. Plug it back in and open ") + page
            + QLatin1Char(':') + undoOrSave;
    } else if (pulled) {
        kind = QStringLiteral("pulled");
        text = capitalised(stick) + QStringLiteral(" was removed during ") + noun + QLatin1Char('.') + stoppedWith
            + QLatin1Char(' ') + (written > 0 ? QStringLiteral("What was saved before it went is kept")
                           : QStringLiteral("Nothing was written"))
            + (staged ? (written > 0 ? QStringLiteral(", and the rest is still staged.")
                                     : QStringLiteral(", and the changes are still staged."))
                          + QStringLiteral(" Plug it back in and press Save on ") + page + QLatin1Char('.')
                      : QStringLiteral("."));
    } else if (!error.isEmpty()) {
        kind = QStringLiteral("failed");
        text = capitalised(noun) + QStringLiteral(" on ") + stick + QStringLiteral(" did not finish. ") + withStop(error);
        if (interrupted) {
            text += QStringLiteral(" Part of it may be on the stick. Open ") + page + QLatin1Char(':') + undoOrSave;
        } else if (staged) {
            text += rolledBack || written == 0
                ? QStringLiteral(" Nothing on the stick changed, and the changes are still staged.")
                : QStringLiteral(" What was written is kept, and the rest is still staged.");
            text += QStringLiteral(" Open ") + page + QStringLiteral(" to save again, or discard them there.");
        }
    } else if (cancelled) {
        kind = QStringLiteral("cancelled");
        if (written == 0) {
            text = capitalised(noun) + QStringLiteral(" on ") + stick
                + QStringLiteral(" was cancelled before anything was written.")
                + (staged ? QStringLiteral(" The changes are still staged. Open ") + page
                                + QStringLiteral(" to save them, or discard them.")
                          : QString());
        } else {
            text = capitalised(noun) + QStringLiteral(" on ") + stick + QStringLiteral(" was cancelled. ") + count
                + QStringLiteral(" before it stopped")
                + (staged ? QStringLiteral(", and the rest is still staged. Open ") + page
                                + QStringLiteral(" to save it, or discard the rest.")
                          : QStringLiteral("."));
        }
    } else if (skipped > 0 || written < total || !warning.isEmpty() || !notes.isEmpty()) {
        kind = QStringLiteral("partial");
        text = (written == total ? count
                                 : QString::number(written) + QStringLiteral(" of ") + QString::number(total)
                                       + QLatin1Char(' ') + unitFor(total, unit) + QLatin1Char(' ') + verb)
            + QStringLiteral(" on ") + stick + QLatin1Char('.');
        if (skipped > 0) {
            text += QLatin1Char(' ') + QString::number(skipped)
                + (skipped == 1 ? QStringLiteral(" was skipped.") : QStringLiteral(" were skipped."))
                + QStringLiteral(" Show details says why.");
        } else {
            text += QStringLiteral(" Show details says more.");
        }
    } else {
        kind = QStringLiteral("whole");
        if (written == 0 && alreadyDone > 0) {
            text = QString::number(alreadyDone) + QLatin1Char(' ') + unitFor(alreadyDone, unit)
                + QStringLiteral(" already there on ") + stick + QStringLiteral(", nothing ") + verb + QLatin1Char('.');
        } else if (written == 0) {
            text = QStringLiteral("Nothing ") + verb + QStringLiteral(" on ") + stick + QLatin1Char('.');
        } else {
            text = count + QStringLiteral(" on ") + stick + QLatin1Char('.');
        }
    }
    return {{QStringLiteral("kind"), kind}, {QStringLiteral("text"), text}};
}

void EditSessionRegistry::noteBackgroundResult(const QString &libraryId, LibraryEditSession *session,
                                               const QVariantMap &summary)
{
    const QString tag = summary.value(QStringLiteral("backgroundTag")).toString();
    // One line per stick: its last save. Any save of the stick that ends
    // takes the old line off, a modal one too.
    const auto before = m_backgroundResults.size();
    m_backgroundResults.erase(std::remove_if(m_backgroundResults.begin(), m_backgroundResults.end(),
                                             [&libraryId](const auto &r) { return r.libraryId == libraryId; }),
                              m_backgroundResults.end());
    if (!barReportsSave(tag) || !summary.value(QStringLiteral("passive")).toBool()) {
        if (m_backgroundResults.size() != before) {
            emit backgroundResultsChanged();
            emit stateChanged();
        }
        return;
    }
    BackgroundResult result;
    result.id = ++m_nextBackgroundResult;
    result.libraryId = libraryId;
    result.tag = tag;
    const QString label = session->stickLabel();
    result.stickName = label.isEmpty() ? QString() : QStringLiteral("USB Stick ") + label;
    result.strongId = summary.value(QStringLiteral("backgroundStrongId")).toString();
    result.summary = summary;
    result.pulled = !session->stickPresent();
    result.session = session;
    // What this save left staged, the changes themselves: its rest, and
    // only that.
    for (const auto &change : session->pendingChanges()) {
        result.rest.push_back(change);
    }
    result.mayBePulled = !summary.value(QStringLiteral("error")).toString().isEmpty() && session->stickPresent();
    result.endedAtMs = QDateTime::currentMSecsSinceEpoch();
    m_backgroundResults.push_back(std::move(result));
    emit backgroundResultsChanged();
    emit stateChanged();
}

QString EditSessionRegistry::backgroundSaveGone(const QString &tag, const QString &name, bool writeStarted)
{
    const QString stick = name.isEmpty() ? QStringLiteral("the stick") : name;
    if (writeStarted) {
        return capitalised(stick) + QStringLiteral(" was removed while ") + backgroundSaveNoun(tag)
            + QStringLiteral(" was writing. Seabass is stopping it; the bar then says what is on the stick and what "
                             "to do.");
    }
    return capitalised(stick) + QStringLiteral(" was removed. Plug the same stick back in to carry on, or press Cancel.");
}

QVariantList EditSessionRegistry::backgroundResults() const
{
    QVariantList lines;
    for (const BackgroundResult &r : m_backgroundResults) {
        // Saving again: its row shows that, and its new end replaces this.
        if (r.session && r.session->writing()) {
            continue;
        }
        const bool staged = !restStillStaged(r).empty();
        const bool interrupted = r.session && r.session->interruptedSave();
        QVariantMap line = backgroundSaveResult(r.summary, r.stickName, r.pulled, staged, interrupted);
        line[QStringLiteral("interrupted")] = interrupted;
        line[QStringLiteral("id")] = r.id;
        line[QStringLiteral("libraryId")] = r.libraryId;
        line[QStringLiteral("tag")] = r.tag;
        line[QStringLiteral("page")] = backgroundSavePage(r.tag);
        line[QStringLiteral("strongId")] = r.strongId;
        line[QStringLiteral("stickName")] = r.stickName;
        line[QStringLiteral("staged")] = staged;
        // Discard the rest from the bar only when the rest is all that is
        // staged: a discard of the session, which every page hears of.
        line[QStringLiteral("discardable")] = staged && restIsAllStaged(r);
        line[QStringLiteral("summary")] = r.summary;
        lines.append(line);
    }
    return lines;
}

void EditSessionRegistry::dismissBackgroundResult(int id)
{
    const auto before = m_backgroundResults.size();
    m_backgroundResults.erase(std::remove_if(m_backgroundResults.begin(), m_backgroundResults.end(),
                                             [id](const auto &r) { return r.id == id; }),
                              m_backgroundResults.end());
    if (m_backgroundResults.size() != before) {
        emit backgroundResultsChanged();
        emit stateChanged();
    }
}

std::vector<std::shared_ptr<PendingChange>> EditSessionRegistry::restStillStaged(const BackgroundResult &result) const
{
    if (!result.session || result.session->writing()) {
        return {};
    }
    std::vector<std::shared_ptr<PendingChange>> rest;
    for (const auto &change : result.session->pendingChanges()) {
        const bool ours = std::any_of(result.rest.begin(), result.rest.end(),
                                      [&change](const auto &mine) { return mine.lock() == change; });
        if (ours) {
            rest.push_back(change);
        }
    }
    return rest;
}

bool EditSessionRegistry::restIsAllStaged(const BackgroundResult &result) const
{
    return result.session && !result.session->writing()
           && restStillStaged(result).size() == result.session->pendingChanges().size();
}

void EditSessionRegistry::discardBackgroundRest(int id)
{
    for (const BackgroundResult &r : m_backgroundResults) {
        if (r.id == id) {
            // Only what this save left, and only when that is all that is
            // staged: then it is a discard of the session, which the pages
            // hear of (changesDiscarded). Anything staged since stays; the
            // line then offers its page instead (#371).
            if (!restStillStaged(r).empty() && restIsAllStaged(r)) {
                r.session->discard();
            }
            break;
        }
    }
    dismissBackgroundResult(id);
}

int EditSessionRegistry::queuedImports() const
{
    int count = 0;
    for (const auto &[owner, queued] : m_queuedImports) {
        count += queued;
    }
    return count;
}

void EditSessionRegistry::setQueuedImports(const QObject *owner, int count)
{
    const int before = queuedImports();
    if (count > 0) {
        m_queuedImports[owner] = count;
    } else {
        m_queuedImports.erase(owner);
    }
    if (queuedImports() != before) {
        emit queuedImportsChanged();
    }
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
        m_mediaController->setEjectGuard([this](const QString &mountPoint) { return ejectRefusal(mountPoint); });
        connect(m_mediaController, &MediaController::stickRemoved, this, &EditSessionRegistry::onStickRemoved);
        connect(m_mediaController, &MediaController::stickReturned, this, &EditSessionRegistry::onStickReturned);
        // A landed save may have levelled the player's import record with
        // export.pdb: the stick card's "Sync Needed" badge is asked again.
        connect(this, &EditSessionRegistry::saveFinished, m_mediaController, &MediaController::refreshSyncNeeded);
        // "Writes slowly" on the stick card, from what saves measured.
        m_mediaController->setSlowWriteLookup([](const std::string &stickRoot, const std::string &stickLabel) {
            const auto key = stickWriteKeyFor(stickRoot, stickLabel);
            return key ? stickSpeedAnswerFor(*key) : domain::StickSpeedAnswer();
        });
        m_mediaController->setStickTroubleLookup(stickTroubleNow);
        // A stick unplugged while Seabass was closed (#532).
        connect(
            m_mediaController, &MediaController::sticksListed, this,
            [this] {
                QMap<QString, QString> keys;
                for (const application::DetectedStick &stick : m_mediaController->sticksModel()->sticks()) {
                    if (stick.mounted && !stick.isFolder) {
                        const QString place = qtPathFromUtf8(stick.mountPoint);
                        keys.insert(place, FailedFlushStore::keyFor(strongStickIdentityAt(place), place));
                    }
                }
                FailedFlushStore().sticksAtStart(keys);
            },
            Qt::SingleShotConnection);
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
    connect(session, &LibraryEditSession::stateChanged, this, [this, libraryId, session] {
        if (m_saveAllWaits && !session->writing()) {
            // Once whoever hears of this end has: maybe what it waits for.
            QMetaObject::invokeMethod(this, [this] {
                if (m_saveAllWaits) {
                    saveAllNext();
                }
            }, Qt::QueuedConnection);
        }
        // Save All's save in hand was owed and is dropped without running:
        // with a reason it did not finish; without one nothing was left to
        // save, and the next starts.
        if (!m_saveAllOwed || m_saveAllStarting || m_saveAllQueue.empty() || m_saveAllQueue.front() != libraryId) {
            return;
        }
        if (session->writing()) {
            m_saveAllOwed = false;  // it runs now: its saveFinished goes on
            return;
        }
        if (session->saveOwed()) {
            return;
        }
        m_saveAllOwed = false;
        m_saveAllQueue.erase(m_saveAllQueue.begin());
        if (session->owedSaveDropped().isEmpty()) {
            saveAllNext();
        } else {
            endSaveAll(session, stickNameFor(libraryId, session->stickLabel()), QStringLiteral("failed"));
        }
    });
    connect(session, &LibraryEditSession::pendingChanged, this, &EditSessionRegistry::stateChanged);
    connect(session, &LibraryEditSession::saveFinished, this, [this, libraryId, session](const QVariantMap &summary) {
        noteBackgroundResult(libraryId, session, summary);
        // Save All's save in hand ended: the next starts first, so that
        // whoever hears of this end sees Save All still going.
        const bool saveAllsOwn =
            !m_saveAllStarting && !m_saveAllWaits && !m_saveAllQueue.empty() && m_saveAllQueue.front() == libraryId && !session->writing();
        m_openPageRows->written(libraryId);
        emit saveFinished(libraryId, summary);
        if (saveAllsOwn && !m_saveAllQueue.empty() && m_saveAllQueue.front() == libraryId) {
            const bool ended = summary.value(QStringLiteral("error")).toString().isEmpty()
                && !summary.value(QStringLiteral("cancelled")).toBool() && !session->dirty();
            m_saveAllQueue.erase(m_saveAllQueue.begin());
            if (ended) {
                saveAllNext();
            } else {
                endSaveAll(session, stickNameFor(libraryId, session->stickLabel()),
                           summary.value(QStringLiteral("cancelled")).toBool() ? QStringLiteral("cancelled")
                                                                               : QStringLiteral("failed"));
            }
        }
    });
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
    // Both copies can be in at once: the one this page is for counts.
    dropIfOfACopy(libraryId, mountPointForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath));
    LibraryEditSession *session = ensureSession(libraryId, stickLabel);
    session->setLibraryPaths(rekordboxPath, enginePath);
    session->addRef();
    return session;
}

void EditSessionRegistry::closeSession(const QString &libraryId)
{
    LibraryEditSession *session = findSession(libraryId);
    if (!session) {
        return;
    }
    session->release();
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
        // Except its undo, which the next session on this library offers.
        if (session->canUndo()) {
            m_keptSaves[libraryId] = KeptSave{session->lastSaveBackups(), session->interruptedSave(),
                                              QString::fromStdString(session->stickBackupDir()),
                                              session->lastSaveFingerprints()};
        }
        m_sessions.erase(libraryId);
        session->deleteLater();
        emit sessionsChanged();
        emit stateChanged();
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

void EditSessionRegistry::dropIfOfACopy(const QString &libraryId, const QString &root)
{
    LibraryEditSession *session = findSession(libraryId);
    if (session && session->refs() == 0 && session->anotherStickThere(root)) {
        dropIfIdle(session);
    }
}

bool EditSessionRegistry::hasSession(const QString &libraryId) const
{
    return findSession(libraryId) != nullptr;
}

std::optional<EditSessionRegistry::KeptSave> EditSessionRegistry::takeKeptSave(const QString &libraryId,
                                                                                const QString &backupDir)
{
    auto it = m_keptSaves.find(libraryId);
    if (it == m_keptSaves.end()) {
        return std::nullopt;
    }
    // Another folder is another copy of the stick under the same id (two
    // mounts of one image, or the tests' scratch copies): its save is not
    // this session's to undo. Left kept, for a session that is on it.
    if (it->second.stickBackupDir != backupDir) {
        return std::nullopt;
    }
    KeptSave kept = std::move(it->second);
    m_keptSaves.erase(it);
    return kept;
}

QStringList EditSessionRegistry::lastSaveBackupIds(const QString &libraryId) const
{
    QStringList ids;
    if (const LibraryEditSession *session = findSession(libraryId)) {
        ids = session->lastSaveBackupIds();
    }
    if (auto it = m_keptSaves.find(libraryId); it != m_keptSaves.end()) {
        for (const auto &backup : it->second.backups) {
            if (!ids.contains(backup.id)) {
                ids << backup.id;
            }
        }
    }
    return ids;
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
                            QString::fromStdString(infrastructure::local::browsedBackupRefusal(name.toStdString())),
                            QStringLiteral("readOnly"));
}

namespace
{
EditSessionRegistry::StickIdentityProbe &stickIdentityProbe()
{
    static EditSessionRegistry::StickIdentityProbe probe;
    return probe;
}

EditSessionRegistry::StickRootOfFolder &stickRootOfFolder()
{
    static EditSessionRegistry::StickRootOfFolder lookup;
    return lookup;
}
}  // namespace

void EditSessionRegistry::setStickIdentityProbeForTesting(StickIdentityProbe probe)
{
    stickIdentityProbe() = std::move(probe);
}

EditSessionRegistry::ProbedIdentity EditSessionRegistry::probeStickIdentity(const QString &stickRoot)
{
    if (stickRoot.isEmpty()) {
        return {};
    }
    if (const auto &probe = stickIdentityProbe()) {
        return probe(stickRoot);
    }
    if (m_mediaController) {
        if (const auto identity = m_mediaController->lastKnownIdentity(stickRoot.toStdString())) {
            const std::string strong = identity->strongId();
            if (!strong.empty()) {
                return {QString::fromStdString(strong), true};
            }
            return {QString::fromStdString(identity->libraryId()), false};
        }
    }
    // Not listed: the fallback's id, never trusted to tell sticks apart.
    return {libraryIdForPath(stickRoot), false};
}

QString EditSessionRegistry::strongStickIdentityAt(const QString &stickRoot)
{
    const ProbedIdentity probed = probeStickIdentity(stickRoot);
    return probed.strong ? probed.id : QString();
}

namespace
{
application::StickIdentity asStickIdentity(const EditSessionRegistry::ProbedIdentity &probed)
{
    application::StickIdentity identity;
    if (probed.strong) {
        identity.filesystemUuid = probed.id.toStdString();
        identity.hardwareSerial = probed.serial.toStdString();
    }
    return identity;
}
}  // namespace

application::StickIdentity EditSessionRegistry::freshStickIdentityAt(const QString &stickRoot)
{
    if (stickRoot.isEmpty()) {
        return {};
    }
    if (const auto &probe = stickIdentityProbe()) {
        return asStickIdentity(probe(stickRoot));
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

application::StickIdentity EditSessionRegistry::stickIdentityAt(const QString &stickRoot) const
{
    if (const auto &probe = stickIdentityProbe(); probe && !stickRoot.isEmpty()) {
        return asStickIdentity(probe(stickRoot));
    }
    if (stickRoot.isEmpty() || !m_mediaController) {
        return {};
    }
    return m_mediaController->lastKnownIdentity(stickRoot.toStdString()).value_or(application::StickIdentity{});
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
        if (noted != m_pageSticks.end() && !noted->stick.strongId().empty()
            && !(noted->formatted && !swapped(*noted) && noted->stick.isAnotherThan(stickIdentityAt(root)))) {
            now.push_back(*noted);
            continue;
        }
        now.push_back({page, root, entry.value(QStringLiteral("label")).toString(), libraryIdForPath(root),
                       stickIdentityAt(root), false, entry.value(QStringLiteral("showsReadBelow")).toBool()});
    }
    m_pageSticks = std::move(now);
    std::vector<OpenPageRows::Page> open;
    for (const PageStick &opened : m_pageSticks) {
        open.push_back({opened.page, opened.root, opened.libraryId, opened.showsReadBelow});
    }
    m_openPageRows->note(open);
}

bool EditSessionRegistry::rowsAreOld(QObject *page) const
{
    return m_openPageRows->isOld(page);
}

bool EditSessionRegistry::rowsMayBeOld(QObject *page) const
{
    return m_openPageRows->mayBeOld(page);
}

void EditSessionRegistry::pageReadsAgain(QObject *page)
{
    m_openPageRows->readAgain(page);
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
            return {{QStringLiteral("label"), opened.label}, {QStringLiteral("libraryId"), opened.libraryId}};
        }
    }
    return {};
}

QVariantMap EditSessionRegistry::unfinishedRestoreAt(const QString &mountPoint)
{
    const QString id = strongStickIdentityAt(mountPoint);
    QVariantMap said;
    if (const auto flush = FailedFlushStore().find(FailedFlushStore::keyFor(id, mountPoint)); flush && !flush->unplugged) {
        said.insert(QStringLiteral("notAllTaken"), true);
        said.insert(QStringLiteral("notAllTakenAgain"), flush->again);
    }
    if (id.isEmpty()) {
        return said;
    }
    const UnfinishedRestoreStore::Result found = UnfinishedRestoreStore().find(id);
    switch (found.lookup) {
    case UnfinishedRestoreStore::Lookup::Unknown:
        said.insert(QStringLiteral("unknown"), true);
        break;
    case UnfinishedRestoreStore::Lookup::None:
        break;
    case UnfinishedRestoreStore::Lookup::Found:
        said.insert(QStringLiteral("found"), true);
        said.insert(QStringLiteral("backupName"), found.restore.backupName);
        break;
    }
    return said;
}

void EditSessionRegistry::noteUnfinishedRestoresChanged()
{
    ++m_unfinishedRestoresRevision;
    // The signal is heard on the registry's own thread: a restore notes
    // its record from its worker.
    QMetaObject::invokeMethod(this, &EditSessionRegistry::unfinishedRestoresChanged, Qt::AutoConnection);
}

QString EditSessionRegistry::writeRefusalFor(const QString &lockId, const QString &path, const QString &expectedStrongId)
{
    if (path.isEmpty()) {
        return {};
    }
    if (LibraryEditSession *session = findSession(lockId)) {
        // The session's own verdict wins. A session with no stick id of its
        // own fails open and says nothing, so the page's scan id below still
        // decides (#290).
        const QString reason = session->notTheStickReason();
        if (!reason.isEmpty()) {
            return reason;
        }
    }
    const QString root = mountPointForPath(path);
    if (!anotherStickAt(path)) {
        if (expectedStrongId.isEmpty()) {
            return {};
        }
        const QString there = strongStickIdentityAt(root);
        if (there.isEmpty() || there == expectedStrongId) {
            return {};
        }
    }
    return QStringLiteral("The stick at %1 is not the one this page read: another stick is there now. Nothing "
                          "was written. Put the stick it read back in to write to it, or open the stick that is there "
                          "from the stick list.")
        .arg(root);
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

QVariantMap EditSessionRegistry::mountedStickFor(const QString &libraryId, const QString &expectedStrongId)
{
    if (libraryId.isEmpty() || !m_mediaController) {
        return {};
    }
    const auto stick = m_mediaController->stickForLibraryId(libraryId);
    if (!stick || !stick->mounted) {
        return {};
    }
    // A stick that shares the id (a label and a size, or a UUID a clone
    // keeps) is not the one that was saved: the strong id taken when the
    // save started must be the one found now.
    if (!expectedStrongId.isEmpty()
        && strongStickIdentityAt(QString::fromStdString(stick->mountPoint)) != expectedStrongId) {
        return {};
    }
    // Paths as a page holds them, with forward slashes (qt_path.hpp): the
    // stick list keeps the native spelling, and a session compares these.
    return {{QStringLiteral("stickLabel"), QString::fromStdString(stick->label)},
            {QStringLiteral("rekordboxPath"), qtPathFromUtf8(stick->rekordboxPath.value_or(std::string()))},
            {QStringLiteral("enginePath"), qtPathFromUtf8(stick->enginePath.value_or(std::string()))}};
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
    // No media controller (tests) or a mount point it never saw.
    return libraryIdReadFromMount(mountPoint);
}

QString EditSessionRegistry::libraryIdReadFromMount(const QString &mountPoint)
{
    // The filesystem-UUID-else-label+size rule MediaController keys by.
    std::string label = pathToUtf8(pathFromQString(mountPoint).filename());
    auto info = infrastructure::system::readStickHardwareInfo(mountPoint.toStdString(), label);
    return QString::fromStdString(info.stickIdentifier);
}

QString EditSessionRegistry::libraryIdOfDriveHolding(const QString &folder)
{
    if (const auto &lookup = stickRootOfFolder()) {
        const QString root = lookup(folder);
        return root.isEmpty() ? QString() : libraryIdForPath(root);
    }
    const QStorageInfo storage(folder);
    if (!storage.isValid() || !storage.isReady()) {
        return {};
    }
    return libraryIdForPath(storage.rootPath());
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

QString EditSessionRegistry::stickNameFor(const QString &libraryId, const QString &stickLabel) const
{
    // The stick list first: what a caller passes can be another name
    // (Format passes the one the stick is to get), and is often empty.
    QString name;
    if (m_mediaController) {
        if (const auto stick = m_mediaController->stickForLibraryId(libraryId)) {
            name = QString::fromStdString(stick->label);
        }
    }
    const LibraryEditSession *session = findSession(libraryId);
    if (name.isEmpty() && session) {
        name = session->stickLabel();
    }
    if (name.isEmpty()) {
        name = stickLabel;
    }
    return name;
}

QString EditSessionRegistry::heldInProcessSentence(const QString &libraryId, const QString &stickLabel) const
{
    const auto it = m_directHolds.find(libraryId);
    QString name = stickNameFor(libraryId, stickLabel);
    if (name.isEmpty() && it != m_directHolds.end()) {
        name = it->second.jobLabel;
    }
    if (name.isEmpty()) {
        name = libraryId;
    }
    const LibraryEditSession *session = findSession(libraryId);
    // A backup or a restore says what it is (#402).
    if (it != m_directHolds.end() && it->second.writes > 0 && !it->second.purpose.isEmpty()) {
        return jobSentence(it->second.purpose, name);
    }
    const bool writing = (it != m_directHolds.end() && it->second.writes > 0) || (session && session->writing());
    if (session && session->writing()) {
        if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
            return QStringLiteral("Seabass is %1 %2 right now. Wait for it, or press Cancel on the bar at the bottom "
                                  "of the window.")
                .arg(doing, name);
        }
    }
    return (writing ? QStringLiteral("Another Seabass task is writing to %1 right now.")
                    : QStringLiteral("A recording from %1 is being saved as FLAC right now."))
        .arg(name);
}

QString EditSessionRegistry::backgroundSaveDoing(const QString &tag)
{
    if (tag == QLatin1String("dedup")) {
        return QStringLiteral("cleaning up duplicates on");
    }
    if (tag == QLatin1String("sync")) {
        return QStringLiteral("syncing cue points on");
    }
    if (tag == QLatin1String("rekordbox-export-sync")) {
        return QStringLiteral("syncing the rekordbox export to Engine DJ on");
    }
    if (tag == QLatin1String("beat-grids")) {
        return QStringLiteral("copying beat grids and waveforms on");
    }
    if (tag == QLatin1String("beat-grids-restore")) {
        return QStringLiteral("restoring Engine's analysis on");
    }
    if (tag == QLatin1String("beat-grids-reanalyse")) {
        return QStringLiteral("leaving tracks for the player to analyse again on");
    }
    return {};
}

QString EditSessionRegistry::jobSentence(const QString &purpose, const QString &name)
{
    if (purpose == QLatin1String("backup-archive")) {
        return QStringLiteral("Seabass is writing a backup to %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("restore")) {
        return QStringLiteral("Seabass is restoring a backup to %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("restore-source")) {
        return QStringLiteral("Seabass is restoring a backup from %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("restore-archive")) {
        return QStringLiteral("Seabass is restoring a backup of %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("copy")) {
        return QStringLiteral("Seabass is copying %1 to another stick right now.").arg(name);
    }
    if (purpose == QLatin1String("clone")) {
        return QStringLiteral("Seabass is copying a library onto %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("archive-delete")) {
        return QStringLiteral("Seabass is deleting a backup on %1 right now.").arg(name);
    }
    if (purpose == QLatin1String("archive-compact")) {
        return QStringLiteral("Seabass is compacting a backup on %1 right now.").arg(name);
    }
    return QStringLiteral("Seabass is backing up %1 right now.").arg(name);
}

namespace
{
// When a job's stick is free again, and what to do meanwhile: the end of
// every sentence jobRefusalSentence() says.
QString jobDoneWhen(const QString &purpose)
{
    if (purpose == QLatin1String("copy") || purpose == QLatin1String("clone")) {
        return QStringLiteral("when the copy is done, or cancel the copy.");
    }
    // Managing the backups on a drive (#371): short, and not cancelled.
    if (purpose.startsWith(QLatin1String("archive-"))) {
        return QStringLiteral("when that is done.");
    }
    return purpose.startsWith(QLatin1String("backup")) ? QStringLiteral("when the backup is done, or cancel the backup.")
                                              : QStringLiteral("when the restore is done.");
}
}  // namespace

QString EditSessionRegistry::jobNextStep(const QString &purpose)
{
    if (purpose.startsWith(QLatin1String("backup")) || purpose.startsWith(QLatin1String("restore"))) {
        return QStringLiteral(" Nothing was written. Try again ") + jobDoneWhen(purpose);
    }
    return QStringLiteral(" Nothing was written.");
}

std::pair<QString, QString> EditSessionRegistry::stickJobFor(const QString &libraryId, const QString &mountPoint) const
{
    if (!libraryId.isEmpty()) {
        const auto it = m_directHolds.find(libraryId);
        if (it != m_directHolds.end() && it->second.writes > 0 && !it->second.purpose.isEmpty()) {
            return {it->second.purpose, stickNameFor(libraryId, it->second.jobLabel)};
        }
    }
    if (!mountPoint.isEmpty()) {
        if (const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(mountPoint))) {
            return {QString::fromStdString(job->purpose), jobStickName(mountPoint)};
        }
    }
    // The stick an edit session has, under the name the session knows it by.
    if (const LibraryEditSession *session = libraryId.isEmpty() ? nullptr : findSession(libraryId)) {
        for (const QString &root : {session->stickRoot(), session->mountPoint()}) {
            if (root.isEmpty()) {
                continue;
            }
            if (const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(root))) {
                return {QString::fromStdString(job->purpose), stickNameFor(libraryId, session->stickLabel())};
            }
        }
    }
    return {};
}

QString EditSessionRegistry::stickJobKind(const QString &libraryId, const QString &mountPoint) const
{
    return stickJobFor(libraryId, mountPoint).first;
}

QString EditSessionRegistry::jobRefusal(const QString &libraryId, const QString &action, const QString &mountPoint) const
{
    const auto [purpose, name] = stickJobFor(libraryId, mountPoint);
    if (purpose.isEmpty()) {
        return {};
    }
    return jobRefusalSentence(purpose, name, action);
}

QString EditSessionRegistry::jobRefusalSentence(const QString &purpose, const QString &name, const QString &action)
{
    const bool backup = purpose == QLatin1String("backup");
    // The job's own card opens its page.
    if ((backup && action == QLatin1String("backup")) || (purpose == QLatin1String("restore") && action == QLatin1String("restore"))) {
        return {};
    }
    // Reads are refused only by a restore or a copy onto the stick (#342,
    // #623): a backup only reads it, a restore's source is only read.
    const bool read = action == QLatin1String("browse") || action == QLatin1String("open")
        || action == QLatin1String("play") || action == QLatin1String("leave") || action == QLatin1String("saveFrom");
    const bool copyOnto = purpose == QLatin1String("clone");
    if (read && purpose != QLatin1String("restore") && !copyOnto) {
        return {};
    }
    // A copy stops with its page, which is open for as long as it runs: no
    // page is closed for it, as that would take the copy's own along.
    if (copyOnto && action == QLatin1String("leave")) {
        return {};
    }
    const QString when = jobDoneWhen(purpose);
    QString next;
    if (action == QLatin1String("browse")) {
        next = QStringLiteral("Browse it ");
    } else if (action == QLatin1String("open")) {
        next = QStringLiteral("Open it ");
    } else if (action == QLatin1String("play")) {
        next = QStringLiteral("Play its tracks ");
    } else if (action == QLatin1String("saveFrom")) {
        // A save elsewhere that copies tracks from the stick (#342).
        next = QStringLiteral("Your changes copy tracks from it, so they stay staged; press Save ");
    } else if (action == QLatin1String("leave")) {
        // A page open on the stick when the restore began (Main.qml).
        next = QStringLiteral("Nothing on the stick is read while its library is replaced, so this page closes. "
                              "Open it again ");
    } else if (action == QLatin1String("write")) {
        // A write refused outright, of no named action (DirectWriteHold).
        next = QStringLiteral("Nothing was written. Try again ");
    } else if (action == QLatin1String("import")) {
        next = QStringLiteral("Nothing was copied. Import them ");
    } else if (action == QLatin1String("save")) {
        next = QStringLiteral("Your changes stay staged; press Save ");
    } else if (action == QLatin1String("eject")) {
        next = QStringLiteral("Eject it ");
    } else if (action == QLatin1String("format")) {
        next = QStringLiteral("Format it ");
    } else if (action == QLatin1String("repair")) {
        next = QStringLiteral("Check and repair it ");
    } else if (action == QLatin1String("restore")) {
        next = QStringLiteral("Restore a backup onto it ");
    } else if (action == QLatin1String("clone")) {
        next = QStringLiteral("Copy a library onto it ");
    } else if (action == QLatin1String("copyFrom") && purpose == QLatin1String("restore-archive")) {
        // Nothing holds the stick itself: say why a copy from it waits.
        next = QStringLiteral("A copy from %1 first brings that backup up to date. Copy from it ").arg(name);
    } else if (action == QLatin1String("copyFrom")) {
        next = QStringLiteral("Copy from it ");
    } else if (action == QLatin1String("compare")) {
        next = QStringLiteral("Compare it ");
    } else if (action == QLatin1String("restoreFrom")) {
        next = QStringLiteral("Restore the backup on it ");
    } else if (action == QLatin1String("restoreBackupOf")) {
        // The stick restored to is another: say why the restore waits.
        next = QStringLiteral("The copy first brings the backup of %1 up to date. Restore that backup ").arg(name);
    } else if (action == QLatin1String("freeUp")) {
        next = QStringLiteral("Free up space on it ");
    } else if (action == QLatin1String("speedTest")) {
        next = QStringLiteral("Measure it ");
    } else if (action == QLatin1String("backup")) {
        next = QStringLiteral("Back it up ");
    } else {
        next = QStringLiteral("Try again ");
    }
    return jobSentence(purpose, name) + QLatin1Char(' ') + next + when;
}

QString EditSessionRegistry::formatRefusal(const QString &mountPoint) const
{
    if (mountPoint.isEmpty()) {
        return {};
    }
    const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(mountPoint));
    if (!job) {
        // A backup writing its archive to this drive (#371), a drive with no
        // library on it too.
        if (const auto [purpose, name] = placeJobAt(mountPoint); !purpose.isEmpty()) {
            return jobRefusalSentence(purpose, name, QStringLiteral("format"));
        }
        return {};
    }
    // The one wording (#342): what the Format card says while it is closed.
    return jobRefusalSentence(QString::fromStdString(job->purpose), jobStickName(mountPoint), QStringLiteral("format"));
}

bool EditSessionRegistry::isDriveJob(const QString &purpose)
{
    return purpose == QLatin1String("backup-archive") || purpose == QLatin1String("archive-delete")
        || purpose == QLatin1String("archive-compact");
}

std::pair<QString, QString> EditSessionRegistry::placeJobAt(const QString &place) const
{
    if (place.isEmpty()) {
        return {};
    }
    const std::string here = place.toStdString();
    for (const auto &note : m_looseNotes) {
        if (!isDriveJob(note.activity)) {
            continue;
        }
        for (const QString &noted : note.places) {
            if (noted.isEmpty()) {
                continue;
            }
            const std::string there = noted.toStdString();
            if (application::pathIsAtOrUnder(here, there) || application::pathIsAtOrUnder(there, here)) {
                return {note.activity, note.label.isEmpty() ? jobStickName(noted) : note.label};
            }
        }
    }
    return {};
}

void EditSessionRegistry::setStickRootOfFolderForTesting(StickRootOfFolder lookup)
{
    stickRootOfFolder() = std::move(lookup);
}

std::shared_ptr<void> EditSessionRegistry::holdArchiveRead(const QString &libraryId, const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        return {};
    }
    ArchiveReads &reads = m_archiveReads[libraryId];
    ++reads.count;
    reads.stickLabel = stickLabel;
    emit stateChanged();
    QPointer<EditSessionRegistry> self(this);
    return std::shared_ptr<void>(nullptr, [self, libraryId](void *) {
        if (!self) {
            return;
        }
        const auto it = self->m_archiveReads.find(libraryId);
        if (it != self->m_archiveReads.end() && --it->second.count <= 0) {
            self->m_archiveReads.erase(it);
        }
        emit self->stateChanged();
    });
}

QString EditSessionRegistry::copyFromRefusal(const QString &libraryId, const QString &mountPoint) const
{
    if (QString held = jobRefusal(libraryId, QStringLiteral("copyFrom"), mountPoint); !held.isEmpty()) {
        return held;
    }
    QString id = libraryId;
    if (id.isEmpty() && !mountPoint.isEmpty()) {
        id = m_mediaController ? m_mediaController->libraryIdForMountPoint(mountPoint) : QString();
        if (id.isEmpty()) {
            id = libraryIdReadFromMount(mountPoint);
        }
    }
    // A save of the stick running, a long one in the background too
    // (#371): a copy of it would take its library halfway written.
    if (const LibraryEditSession *session = id.isEmpty() ? nullptr : findSession(id); session && session->writing()) {
        QString name = stickNameFor(id, session->stickLabel());
        if (name.isEmpty()) {
            name = QStringLiteral("this stick");
        }
        if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
            return QStringLiteral("Seabass is %1 %2 right now. A copy now would take a half-written library. Copy from "
                                  "it when that is done, or press Cancel on the bar at the bottom of the window.")
                .arg(doing, name);
        }
        return QStringLiteral("Seabass is saving changes to %1 right now. A copy now would take a half-written "
                              "library. Copy from it when the save is done.")
            .arg(name);
    }
    if (m_archiveReads.empty()) {
        return {};
    }
    const auto it = id.isEmpty() ? m_archiveReads.end() : m_archiveReads.find(id);
    if (it == m_archiveReads.end()) {
        return {};
    }
    QString name = stickNameFor(id, it->second.stickLabel);
    if (name.isEmpty()) {
        name = QStringLiteral("this stick");
    }
    return jobRefusalSentence(QStringLiteral("restore-archive"), name, QStringLiteral("copyFrom"));
}

QString EditSessionRegistry::compareRefusal(const QString &libraryId, const QString &mountPoint) const
{
    if (QString held = jobRefusal(libraryId, QStringLiteral("compare"), mountPoint); !held.isEmpty()) {
        return held;
    }
    if (libraryId.isEmpty()) {
        return {};
    }
    const LibraryEditSession *session = findSession(libraryId);
    QString name = stickNameFor(libraryId, session ? session->stickLabel() : QString());
    if (name.isEmpty()) {
        name = mountPoint.isEmpty() ? QStringLiteral("this stick") : jobStickName(mountPoint);
    }
    if (session && session->writing()) {
        if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
            return QStringLiteral("Seabass is %1 %2 right now. Compare it when that is done, or press Cancel on the bar "
                                  "at the bottom of the window.")
                .arg(doing, name);
        }
        return QStringLiteral("Seabass is saving changes to %1 right now. Compare it when the save is done.").arg(name);
    }
    if (unfinishedSaves().contains(libraryId)) {
        return QStringLiteral("The last save to %1 did not finish, so its library may be half written. Open %1, press %2 "
                              "there, then compare again.")
            .arg(name, session && session->saveFinishesInterruptedFirst() ? QStringLiteral("Carry On or Undo Last Save")
                                                                          : QStringLiteral("Undo Last Save"));
    }
    if (const auto held = m_directHolds.find(libraryId);
        held != m_directHolds.end() && held->second.writes > 0 && held->second.writesLibrary) {
        return QStringLiteral("Another Seabass task is writing to %1 right now. Compare it when that task is done.").arg(name);
    }
    return {};
}

std::shared_ptr<void> EditSessionRegistry::holdCopyFrom(const QString &libraryId, const QString &mountPoint,
                                                        const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        return {};
    }
    CopiesFrom &copies = m_copiesFrom[libraryId];
    ++copies.count;
    copies.mountPoint = mountPoint;
    copies.stickLabel = stickLabel;
    emit stateChanged();
    QPointer<EditSessionRegistry> self(this);
    return std::shared_ptr<void>(nullptr, [self, libraryId](void *) {
        if (!self) {
            return;
        }
        const auto it = self->m_copiesFrom.find(libraryId);
        if (it != self->m_copiesFrom.end() && --it->second.count <= 0) {
            self->m_copiesFrom.erase(it);
        }
        emit self->stateChanged();
    });
}

std::shared_ptr<void> EditSessionRegistry::holdSaveReadingFrom(const QStringList &sourcePaths, SourceReader reader)
{
    const int key = ++m_nextSaveRead;
    m_saveReads[key] = SourceReads{sourcePaths, reader};
    emit stateChanged();
    QPointer<EditSessionRegistry> self(this);
    // Let go where the registry lives: a copy ahead's last owner may be a
    // worker thread that takes its files off.
    return std::shared_ptr<void>(nullptr, [self, key](void *) {
        const auto release = [self, key] {
            if (!self) {
                return;
            }
            self->m_saveReads.erase(key);
            emit self->stateChanged();
        };
        if (!self) {
            return;
        }
        if (QThread::currentThread() == self->thread()) {
            release();
        } else {
            QMetaObject::invokeMethod(self.data(), release, Qt::QueuedConnection);
        }
    });
}

QString EditSessionRegistry::saveReadingRefusal(const QString &targetRoot) const
{
    if (targetRoot.isEmpty()) {
        return {};
    }
    const std::string root = targetRoot.toStdString();
    for (const auto &[key, reads] : m_saveReads) {
        for (const QString &path : reads.paths) {
            if (path.isEmpty() || !infrastructure::stickJobPathMatches(path.toStdString(), root)) {
                continue;
            }
            if (reads.reader == SourceReader::CopyAhead) {
                return QStringLiteral("Not started: Seabass holds tracks copied from %1 for an import that is "
                                      "not saved yet. Restore a backup onto it when the import is saved or "
                                      "cancelled.")
                    .arg(jobStickName(targetRoot));
            }
            return QStringLiteral("Not started: Seabass is saving changes that copy tracks from %1 right now. "
                                  "Restore a backup onto it when the save is done.")
                .arg(jobStickName(targetRoot));
        }
    }
    return {};
}

std::shared_ptr<void> EditSessionRegistry::holdLibraryReads(const QStringList &paths, const QString &readerRoot,
                                                            const QString &readerId, const QString &readerLabel,
                                                            LibraryReader reader)
{
    if (paths.isEmpty()) {
        return {};
    }
    const int key = ++m_nextLibraryRead;
    m_libraryReads[key] = LibraryReads{paths, readerRoot, readerId, readerLabel, reader};
    QPointer<EditSessionRegistry> self(this);
    // Let go where the registry lives: the last owner may be a worker
    // that read the stick, as with holdSaveReadingFrom().
    return std::shared_ptr<void>(nullptr, [self, key](void *) {
        const auto release = [self, key] {
            if (self) {
                self->m_libraryReads.erase(key);
                emit self->stateChanged();
            }
        };
        if (!self) {
            return;
        }
        if (QThread::currentThread() == self->thread()) {
            release();
        } else {
            QMetaObject::invokeMethod(self.data(), release, Qt::QueuedConnection);
        }
    });
}

namespace
{
bool onRoot(const QString &path, const QString &root)
{
    return !path.isEmpty() && !root.isEmpty() && application::pathIsAtOrUnder(path.toStdString(), root.toStdString());
}
}  // namespace

std::set<QString> EditSessionRegistry::librariesAt(const QStringList &paths)
{
    // Asked of each stick once: a save of many tracks names it many times.
    std::set<QString> roots;
    std::set<QString> ids;
    for (const QString &path : paths) {
        const QString root = mountPointForPath(path);
        if (root != path && roots.insert(root).second) {
            ids.insert(libraryIdForPath(path));
        }
    }
    return ids;
}

QString EditSessionRegistry::libraryReadBySaveRefusal(const QString &libraryId, const QString &stickLabel)
{
    for (const auto &[key, reads] : m_libraryReads) {
        if (reads.reader != LibraryReader::Save || reads.readerId == libraryId || !librariesAt(reads.paths).contains(libraryId)) {
            continue;
        }
        const QString reader = stickNameFor(reads.readerId, reads.readerLabel);
        const QString name = stickNameFor(libraryId, stickLabel);
        return QStringLiteral("Not started: Seabass is saving changes to %1 right now that copy tracks from %2, and a "
                              "write to %2 now would change what that save copies. Nothing was written: try again when "
                              "that save is done.")
            .arg(reader.isEmpty() ? QStringLiteral("another stick") : reader,
                 name.isEmpty() ? QStringLiteral("this stick") : name);
    }
    return {};
}

std::set<QString> EditSessionRegistry::unfinishedSaves() const
{
    std::set<QString> unfinished;
    for (const auto &[id, session] : m_sessions) {
        if (session->interruptedSave()) {
            unfinished.insert(id);
        }
    }
    for (const auto &[id, kept] : m_keptSaves) {
        if (kept.interrupted && !findSession(id)) {
            unfinished.insert(id);
        }
    }
    return unfinished;
}

QString EditSessionRegistry::librarySourceRefusal(const QStringList &paths, const QString &ownRoot)
{
    for (const QString &path : paths) {
        if (path.isEmpty() || onRoot(path, ownRoot)) {
            continue;
        }
        for (const auto &[id, session] : m_sessions) {
            const QString root = session->stickRoot();
            if (!session->writing() || root.isEmpty() || root == ownRoot || !onRoot(path, root)) {
                continue;
            }
            QString name = stickNameFor(id, session->stickLabel());
            if (name.isEmpty()) {
                name = QStringLiteral("the other stick");
            }
            if (const QString doing = backgroundSaveDoing(session->runningBackgroundTag()); !doing.isEmpty()) {
                return QStringLiteral("Not saved: these changes copy tracks with their cue points and analysis from "
                                      "%1, and Seabass is %2 it right now. A copy now would take a half-written "
                                      "library. Nothing was written: save again when that is done, or press Cancel "
                                      "on the bar at the bottom of the window.")
                    .arg(name, doing);
            }
            return QStringLiteral("Not saved: these changes copy tracks with their cue points and analysis from %1, "
                                  "and Seabass is saving changes to it right now. A copy now would take a "
                                  "half-written library. Nothing was written: save again when that save is done.")
                .arg(name);
        }
    }
    // Nor after a save of it that did not finish and could not be put back:
    // part of that save is on the stick, until Undo Last Save, Carry On or
    // a later save there. By the library there now, not by the place:
    // another stick may be mounted there since. A session closed meanwhile
    // left its unfinished save behind (m_keptSaves).
    const std::set<QString> unfinished = unfinishedSaves();
    const QString ownId = ownRoot.isEmpty() || unfinished.empty() ? QString() : libraryIdForPath(ownRoot);
    for (const QString &id : unfinished.empty() ? std::set<QString>{} : librariesAt(paths)) {
        if (id.isEmpty() || id == ownId || !unfinished.contains(id)) {
            continue;
        }
        const LibraryEditSession *session = findSession(id);
        QString name = stickNameFor(id, QString());
        if (name.isEmpty()) {
            name = QStringLiteral("the other stick");
        }
        return QStringLiteral("Not saved: these changes copy tracks with their cue points and analysis from %1, and the "
                              "last save to %1 did not finish, so its library may be half written. Nothing was written: "
                              "%2 %1, press %3 there, then save again.")
            .arg(name, libraryPresent(id) ? QStringLiteral("open") : QStringLiteral("plug in and open"),
                 session && session->saveFinishesInterruptedFirst() ? QStringLiteral("Carry On or Undo Last Save")
                                                                    : QStringLiteral("Undo Last Save"));
    }
    // Nor while a direct write has it (Check and Repair, for one). Not one
    // that changes nothing a reader reads, or only reads that stick itself.
    const bool anyWrite = std::any_of(m_directHolds.begin(), m_directHolds.end(),
                                      [](const auto &one) { return one.second.writes > 0; });
    const QString own = ownRoot.isEmpty() || !anyWrite ? QString() : libraryIdForPath(ownRoot);
    for (const QString &id : anyWrite ? librariesAt(paths) : std::set<QString>{}) {
        const auto it = m_directHolds.find(id);
        if (id.isEmpty() || id == own || it == m_directHolds.end() || !it->second.writesLibrary) {
            continue;
        }
        QString name = stickNameFor(id, it->second.jobLabel);
        if (name.isEmpty()) {
            for (const auto &note : it->second.notes) {
                name = name.isEmpty() ? note.label : name;
            }
        }
        return QStringLiteral("Not saved: these changes copy tracks with their cue points and analysis from %1, and "
                              "another Seabass task is writing to it right now. A copy now would take a half-written "
                              "library. Nothing was written: save again when that task is done.")
            .arg(name.isEmpty() ? QStringLiteral("the other stick") : name);
    }
    return {};
}

QString EditSessionRegistry::libraryReadRefusal(const QString &root) const
{
    if (root.isEmpty()) {
        return {};
    }
    for (const auto &[key, reads] : m_libraryReads) {
        if (reads.readerRoot == root) {
            continue;
        }
        for (const QString &path : reads.paths) {
            if (!onRoot(path, root)) {
                continue;
            }
            if (reads.reader == LibraryReader::MetadataBackup) {
                QString stick = stickNameFor(reads.readerId, reads.readerLabel);
                if (stick.isEmpty()) {
                    stick = jobStickName(root);
                }
                return QStringLiteral("Not saved: Seabass is backing up the metadata of %1 to this computer right "
                                      "now, and a write to %1 now would mix the stick before and after in that "
                                      "backup. Nothing was written: save again when the backup is done, or press "
                                      "Cancel on the Metadata Backup page first.")
                    .arg(stick);
            }
            if (reads.reader == LibraryReader::BackupCompare) {
                const QString name = jobStickName(root);
                return QStringLiteral("Not saved: Seabass is reading %1 right now to compare it with another stick, and "
                                      "a write to it now would mix the stick before and after in that. Nothing was "
                                      "written: save again when the comparison is there, or close Update Backup Stick "
                                      "first.")
                    .arg(name.isEmpty() ? QStringLiteral("the stick") : name);
            }
            QString reader = stickNameFor(reads.readerId, reads.readerLabel);
            if (reads.reader == LibraryReader::ExportPrepare) {
                QString name = jobStickName(root);
                for (const auto &[id, session] : m_sessions) {
                    if (session->stickRoot() == root) {
                        name = stickNameFor(id, session->stickLabel());
                        break;
                    }
                }
                return QStringLiteral("Not saved: Seabass is reading %1 right now to prepare an export of its tracks "
                                      "to %2, and a write to %1 now would mix the stick before and after in that "
                                      "export. Nothing was written: save again when the export is prepared, or close "
                                      "Export Playlist first.")
                    .arg(name.isEmpty() ? QStringLiteral("the stick") : name,
                         reader.isEmpty() ? QStringLiteral("another stick") : reader);
            }
            if (reader.isEmpty()) {
                reader = QStringLiteral("another stick");
            }
            QString name;
            for (const auto &[id, session] : m_sessions) {
                if (session->stickRoot() == root) {
                    name = stickNameFor(id, session->stickLabel());
                    break;
                }
            }
            if (name.isEmpty()) {
                name = jobStickName(root);
            }
            return QStringLiteral("Not saved: Seabass is saving changes to %1 right now that copy tracks from %2, and "
                                  "a write to %2 now would change what that save copies. Nothing was written: save "
                                  "again when that save is done.")
                .arg(reader, name);
        }
    }
    return {};
}

QString EditSessionRegistry::copyRunningRefusal(const QString &libraryId, const QString &mountPoint,
                                                const QString &action) const
{
    auto it = libraryId.isEmpty() ? m_copiesFrom.end() : m_copiesFrom.find(libraryId);
    if (it == m_copiesFrom.end() && !mountPoint.isEmpty()) {
        const std::string mount = mountPoint.toStdString();
        it = std::find_if(m_copiesFrom.begin(), m_copiesFrom.end(), [&](const auto &entry) {
            return !entry.second.mountPoint.isEmpty() && application::samePath(entry.second.mountPoint.toStdString(), mount);
        });
    }
    if (it == m_copiesFrom.end()) {
        return {};
    }
    QString name = stickNameFor(it->first, it->second.stickLabel);
    if (name.isEmpty()) {
        name = QStringLiteral("this stick");
    }
    return jobRefusalSentence(QStringLiteral("copy"), name, action);
}

namespace
{
// `folder`, or the nearest folder above it that is there: a backup folder
// is made only once the backup runs (#371).
QString nearestExistingFolder(const QString &folder)
{
    QDir dir(folder);
    for (int up = 0; up < 64 && !dir.exists(); ++up) {
        if (!dir.cdUp()) {
            break;
        }
    }
    return dir.exists() ? dir.absolutePath() : QString();
}
}  // namespace

QString EditSessionRegistry::listedStickRootHolding(const QString &folder) const
{
    if (const auto &lookup = stickRootOfFolder(); lookup && !folder.isEmpty()) {
        return lookup(folder);
    }
    const QString root = listedDriveRootHolding(folder);
    return root.isEmpty() || m_mediaController->libraryIdForMountPoint(root).isEmpty() ? QString() : root;
}

QString EditSessionRegistry::listedDriveRootHolding(const QString &folder) const
{
    if (const auto &lookup = stickRootOfFolder(); lookup && !folder.isEmpty()) {
        return lookup(folder);
    }
    if (folder.isEmpty() || !m_mediaController) {
        return {};
    }
    const QString there = nearestExistingFolder(folder);
    if (there.isEmpty()) {
        return {};
    }
    const QStorageInfo storage(there);
    if (!storage.isValid() || !storage.isReady()) {
        return {};
    }
    const QString root = storage.rootPath();
    for (const application::DetectedStick &stick : m_mediaController->sticksModel()->sticks()) {
        if (!stick.mountPoint.empty() && application::samePath(stick.mountPoint, root.toStdString())) {
            return root;
        }
    }
    return {};
}

QStringList EditSessionRegistry::drivePlaces(const QString &root) const
{
    QStringList places{root};
    if (m_mediaController && !root.isEmpty()) {
        for (const application::DetectedStick &stick : m_mediaController->sticksModel()->sticks()) {
            if (!stick.mountPoint.empty() && application::samePath(stick.mountPoint, root.toStdString())) {
                if (!stick.wholeDiskPath.empty()) {
                    places << QString::fromStdString(stick.wholeDiskPath);
                }
                break;
            }
        }
    }
    return places;
}

QString EditSessionRegistry::nothingWrittenSentence(const QString &libraryId) const
{
    const auto it = m_directHolds.find(libraryId);
    if (it != m_directHolds.end() && it->second.writes > 0) {
        return jobNextStep(it->second.purpose);
    }
    return QStringLiteral(" Nothing was written.");
}

QString EditSessionRegistry::directWriteHoldRefusal(const QString &libraryId) const
{
    const auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end() || it->second.writes == 0) {
        return {};
    }
    return heldInProcessSentence(libraryId, QString()) + nothingWrittenSentence(libraryId);
}

bool EditSessionRegistry::hasDirectHold(const QString &libraryId) const
{
    const auto it = m_directHolds.find(libraryId);
    return it != m_directHolds.end() && it->second.any();
}

std::optional<EditSessionRegistry::Refusal> EditSessionRegistry::enterDirectWrite(const QString &libraryId,
                                                                                  const QString &stickLabel,
                                                                                  HoldKind kind, bool writesStick,
                                                                                  const QString &purpose,
                                                                                  const QString &jobRoot)
{
    if (libraryId.isEmpty()) {
        return std::nullopt;  // nothing to lock against (a blank drive)
    }
    if (isReadOnlyLibrary(libraryId)) {
        reportReadOnlyRefusal(libraryId, stickLabel);
        return Refusal{Refusal::Kind::ReadOnly, {}};
    }
    LibraryEditSession *session = findSession(libraryId);
    // See HoldKind. A save in progress counts as a write having the
    // library (#170).
    DirectHolds &holds = m_directHolds[libraryId];
    const bool besideWrite = holds.writes > 0 && (kind != HoldKind::Plain || holds.writeKind != HoldKind::Plain);
    const bool besideSave = kind != HoldKind::Plain && session && session->writing();
    const bool besideReader = kind == HoldKind::Exclusive && holds.readers > 0;
    if (besideWrite || besideSave || besideReader) {
        const QString sentence = heldInProcessSentence(libraryId, stickLabel) + nothingWrittenSentence(libraryId);
        emit directWriteRefused(libraryId, sentence, QStringLiteral("held"));
        return Refusal{Refusal::Kind::HeldInProcess, {}, sentence};
    }
    // Nor while a save of another stick copies from this one (#371).
    if (writesStick && kind != HoldKind::ExclusiveOfWrites) {
        if (const QString sentence = libraryReadBySaveRefusal(libraryId, stickLabel); !sentence.isEmpty()) {
            emit directWriteRefused(libraryId, sentence, QStringLiteral("held"));
            return Refusal{Refusal::Kind::HeldInProcess, {}, sentence};
        }
    }
    const bool ownsAlready = (session && session->lockHeld()) || holds.any();
    if (!ownsAlready) {
        QString mountPoint;
        if (session) {
            mountPoint = session->mountPoint();
        }
        if (!m_store->tryAcquire(lockTemplate(libraryId, stickLabel, mountPoint))) {
            return Refusal{Refusal::Kind::Locked, lockHolder(libraryId)};
        }
    }
    if (holds.writes == 0) {
        holds.anyFailed = false;
    }
    ++holds.writes;
    holds.writeKind = kind;
    holds.writesLibrary = holds.writesLibrary || (writesStick && kind != HoldKind::ExclusiveOfWrites);
    if (!purpose.isEmpty()) {
        holds.purpose = purpose;
        holds.jobRoot = jobRoot;
        holds.jobLabel = stickLabel;
        holds.jobWritesStick = writesStick;
    }
    // Latched now, not when the stick is seen to go: a write to a vanished
    // drive fails in milliseconds and has let go again long before the
    // stick list notices (and the page's dialog is up before that too).
    // Not for a read-only id: a run that only reads the stick (its archive
    // is elsewhere) has no write to the stick to warn about.
    if (writesStick) {
        m_pulledWrites[libraryId] = QStringLiteral("direct");
    }
    emit stateChanged();
    emit holdsChanged();
    return std::nullopt;
}

void EditSessionRegistry::leaveDirectWriteNothingWritten(const QString &libraryId, bool eraseMark)
{
    auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end() || it->second.writes == 0) {
        return;
    }
    // Only the last hold on the library takes its own mark away; another
    // writer still running owns it.
    if (eraseMark && it->second.writes == 1) {
        m_pulledWrites.erase(libraryId);
    }
    if (--it->second.writes == 0) {
        it->second.writeKind = HoldKind::Plain;
        it->second.writesLibrary = false;
        it->second.purpose.clear();
        it->second.jobRoot.clear();
        it->second.jobLabel.clear();
        it->second.jobWritesStick = false;
        if (!it->second.any()) {
            it->second.forgetActivity();
        }
        releaseCookieIfUnneeded(libraryId);
        emit holdsChanged();
        if (m_pulledWrites.count(libraryId) > 0) {
            // A mark from an earlier write stays, and goes when the stick
            // has stayed there (as leaveDirectWrite does).
            QTimer::singleShot(m_writeSettleMs, this, [this, libraryId]() {
                const auto holds = m_directHolds.find(libraryId);
                const bool writing = holds != m_directHolds.end() && holds->second.writes > 0;
                if (!writing && libraryPresent(libraryId)) {
                    m_pulledWrites.erase(libraryId);
                }
            });
        }
    }
    emit stateChanged();
}

void EditSessionRegistry::leaveDirectWrite(const QString &libraryId, bool succeeded)
{
    auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end() || it->second.writes == 0) {
        return;
    }
    if (!succeeded) {
        it->second.anyFailed = true;
    }
    if (--it->second.writes == 0) {
        m_openPageRows->written(libraryId);
        it->second.writeKind = HoldKind::Plain;
        it->second.writesLibrary = false;
        it->second.purpose.clear();
        it->second.jobRoot.clear();
        it->second.jobLabel.clear();
        it->second.jobWritesStick = false;
        if (!it->second.any()) {
            it->second.forgetActivity();
        }
        releaseCookieIfUnneeded(libraryId);
        emit holdsChanged();
        if (succeeded && !it->second.anyFailed && libraryPresent(libraryId)) {
            // Done and said so, and no write beside it failed: a pull
            // right after ("Done, pull the stick") has nothing to warn
            // about.
            m_pulledWrites.erase(libraryId);
            emit stateChanged();
            return;
        }
        // The write ended, how unknown. Forgotten only once the stick has stayed there
        // for a while: a write cut by a pull ends first, and the stick
        // list hears of the pull later.
        QTimer::singleShot(m_writeSettleMs, this, [this, libraryId]() {
            const auto holds = m_directHolds.find(libraryId);
            const bool writing = holds != m_directHolds.end() && holds->second.writes > 0;
            if (!writing && libraryPresent(libraryId)) {
                m_pulledWrites.erase(libraryId);
            }
        });
    }
    emit stateChanged();
}

std::optional<EditSessionRegistry::Refusal> EditSessionRegistry::enterSharedHold(const QString &libraryId,
                                                                                 const QString &stickLabel)
{
    if (libraryId.isEmpty()) {
        return std::nullopt;
    }
    DirectHolds &holds = m_directHolds[libraryId];
    if (holds.writes > 0 && holds.writeKind == HoldKind::Exclusive) {
        return Refusal{Refusal::Kind::HeldInProcess, {}, heldInProcessSentence(libraryId, stickLabel)};
    }
    const LibraryEditSession *session = findSession(libraryId);
    if (!(session && session->lockHeld()) && !holds.any()) {
        const application::LibraryEditLock cookie =
            lockTemplate(libraryId, stickLabel, session ? session->mountPoint() : QString());
        if (!m_store->tryAcquire(cookie)) {
            const QVariantMap holder = lockHolder(libraryId);
            // Nobody to name: the holder may have let go just now, so once
            // more before it is called a cookie that cannot be made.
            if (!holder.isEmpty() || !m_store->tryAcquire(cookie)) {
                return Refusal{Refusal::Kind::Locked, holder};
            }
        }
    }
    // No stateChanged(): nothing that asks the registry's state counts a
    // read. Eject does (heldLibraries, #371).
    ++holds.readers;
    emit holdsChanged();
    return std::nullopt;
}

void EditSessionRegistry::leaveSharedHold(const QString &libraryId)
{
    auto it = m_directHolds.find(libraryId);
    if (it == m_directHolds.end() || it->second.readers == 0) {
        return;
    }
    --it->second.readers;
    if (!it->second.any()) {
        it->second.forgetActivity();
    }
    releaseCookieIfUnneeded(libraryId);
    emit holdsChanged();
}

void EditSessionRegistry::releaseCookieIfUnneeded(const QString &libraryId)
{
    const LibraryEditSession *session = findSession(libraryId);
    if (!hasDirectHold(libraryId) && !(session && session->lockHeld())) {
        m_store->release(libraryId.toStdString(), m_instanceId);
    }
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

bool EditSessionRegistry::readsFromStick(LibraryEditSession *reader, const QString &root)
{
    if (root.isEmpty() || root == reader->stickRoot()) {
        return false;
    }
    for (const auto &change : reader->pendingChanges()) {
        for (const QString &path : change->libraryReadPaths()) {
            if (onRoot(path, root)) {
                return true;
            }
        }
    }
    return false;
}

void EditSessionRegistry::saveAll(bool carryOnAsked)
{
    if (!m_saveAllQueue.empty()) {
        return;  // Save All runs already
    }
    // What each dirty session's changes read of the others' sticks.
    std::vector<std::pair<QString, LibraryEditSession *>> dirty;
    for (auto &[id, session] : m_sessions) {
        if (session->dirty() && !session->writing()) {
            dirty.emplace_back(id, session);
        }
    }
    const auto reads = [](LibraryEditSession *reader, LibraryEditSession *read) {
        return readsFromStick(reader, read->stickRoot());
    };
    // A stick read by another session goes before that session. Taken in
    // turn: the first whose sticks to read are all placed (or not saved).
    std::vector<QString> order;
    std::vector<std::pair<QString, QString>> eachOther;  // not saved, read with
    std::vector<std::pair<QString, LibraryEditSession *>> left = dirty;
    while (!left.empty()) {
        auto next = std::find_if(left.begin(), left.end(), [&](const auto &candidate) {
            return std::none_of(left.begin(), left.end(), [&](const auto &other) {
                return other.second != candidate.second && reads(candidate.second, other.second);
            });
        });
        if (next == left.end()) {
            // Each reads another still unplaced: the first is saved, and
            // any that it reads and that reads it is not.
            const auto first = left.front();
            std::vector<std::pair<QString, LibraryEditSession *>> kept{first};
            for (std::size_t i = 1; i < left.size(); ++i) {
                if (reads(left[i].second, first.second) && reads(first.second, left[i].second)) {
                    eachOther.emplace_back(left[i].first, first.first);
                } else {
                    kept.push_back(left[i]);
                }
            }
            left = kept;
            next = left.begin();
        }
        order.push_back(next->first);
        left.erase(next);
    }
    m_saveAllQueue = order;
    m_saveAllCarryOn = carryOnAsked;
    if (!m_saveAllQueue.empty()) {
        emit savingAllChanged();
    }
    for (const auto &[id, with] : eachOther) {
        LibraryEditSession *session = findSession(id);
        LibraryEditSession *other = findSession(with);
        const QString name = stickNameFor(id, session ? session->stickLabel() : QString());
        const QString otherName = stickNameFor(with, other ? other->stickLabel() : QString());
        emit saveFinished(id, QVariantMap{
            {QStringLiteral("written"), 0},
            {QStringLiteral("cancelled"), false},
            {QStringLiteral("error"),
             QStringLiteral("Not saved: these changes copy tracks from %1, and the changes to %1 copy tracks from %2, "
                            "so the two cannot be saved in one go. Seabass saves %1 first: save %2 again once that is done.")
                 .arg(otherName.isEmpty() ? QStringLiteral("the other stick") : QStringLiteral("USB Stick ") + otherName,
                      name.isEmpty() ? QStringLiteral("this stick") : QStringLiteral("USB Stick ") + name)}});
    }
    saveAllNext();
}

void EditSessionRegistry::setSaveAllWaits(bool waits)
{
    if (m_saveAllWaits != waits) {
        m_saveAllWaits = waits;
        emit saveAllWaitsChanged();
    }
}

QString EditSessionRegistry::saveAllWaitText() const
{
    LibraryEditSession *next = m_saveAllWaits && m_quitAfterSave && !m_saveAllQueue.empty() ? findSession(m_saveAllQueue.front())
                                                                                            : nullptr;
    if (!next) {
        return {};
    }
    const auto named = [this](const QString &id) {
        const QString name = stickNameFor(id, QString());
        return name.isEmpty() ? QStringLiteral("the stick") : QStringLiteral("USB Stick ") + name;
    };
    for (const auto &[id, session] : m_sessions) {
        if (session->writing() && readsFromStick(next, session->stickRoot())) {
            return QStringLiteral("Waiting for %1 to finish saving. Then %2 saved and Seabass closes.")
                .arg(named(id), m_saveAllQueue.size() == 1
                                    ? named(m_saveAllQueue.front()) + QStringLiteral(" is")
                                    : QStringLiteral("%1 sticks are").arg(m_saveAllQueue.size()));
        }
    }
    return {};
}

void EditSessionRegistry::saveAllNext()
{
    setSaveAllWaits(false);
    while (!m_saveAllQueue.empty()) {
        const QString id = m_saveAllQueue.front();
        LibraryEditSession *session = findSession(id);
        if (!session || !session->dirty() || session->writing()) {
            m_saveAllQueue.erase(m_saveAllQueue.begin());
            continue;
        }
        // A save already running on a stick this one copies from: it goes
        // on when that has ended, however it ended. That one never waits
        // for a save in this queue, so the wait is as long as its save.
        if (std::any_of(m_sessions.begin(), m_sessions.end(), [&](const auto &other) {
                return other.second->writing() && readsFromStick(session, other.second->stickRoot());
            })) {
            setSaveAllWaits(true);
            return;
        }
        if (m_saveAllCarryOn && session->saveFinishesInterruptedFirst()) {
            session->confirmCarryOn();
        }
        m_saveAllStarting = true;
        session->save();
        m_saveAllStarting = false;
        if (session->writing() || session->saveOwed()) {
            // Its end starts the next. A save owed (an import copying
            // ahead takes it) ends when it has run, or when it is dropped
            // (see ensureSession).
            m_saveAllOwed = session->saveOwed() && !session->writing();
            return;
        }
        // Refused before it began: its summary said why. The rest waits.
        m_saveAllQueue.erase(m_saveAllQueue.begin());
        endSaveAll(session, stickNameFor(id, session->stickLabel()), QStringLiteral("refused"));
        return;
    }
    emit savingAllChanged();
}

void EditSessionRegistry::endSaveAll(LibraryEditSession *after, const QString &afterName, const QString &reason)
{
    m_saveAllOwed = false;
    setSaveAllWaits(false);
    if (reason.isEmpty() || !after) {
        m_saveAllQueue.clear();
        emit savingAllChanged();
        return;
    }
    // Only the saves that copy from that stick, or from one of them, are
    // not started: the queue is in order, so one pass finds them all.
    // Saves of sticks that do not depend on it go on.
    const QString name = afterName.isEmpty() ? QStringLiteral("another stick") : QStringLiteral("USB Stick ") + afterName;
    const QString how = reason == QLatin1String("cancelled") ? QStringLiteral("was cancelled")
                                                             : QStringLiteral("did not finish");
    std::vector<QString> stoppedRoots{after->stickRoot()};
    std::vector<QString> kept;
    for (const QString &id : std::exchange(m_saveAllQueue, {})) {
        LibraryEditSession *session = findSession(id);
        if (!session) {
            continue;
        }
        const bool dependsOnStopped = std::any_of(stoppedRoots.begin(), stoppedRoots.end(), [&](const QString &root) {
            return readsFromStick(session, root);
        });
        if (!dependsOnStopped) {
            kept.push_back(id);
            continue;
        }
        stoppedRoots.push_back(session->stickRoot());
        if (!session->dirty()) {
            continue;
        }
        emit saveFinished(id, QVariantMap{
            {QStringLiteral("written"), 0},
            {QStringLiteral("cancelled"), false},
            {QStringLiteral("error"),
             QStringLiteral("Not saved: the save of %1 before it %2, so Seabass did not start this one. Its "
                            "changes are still staged")
                 .arg(name, how)}});
    }
    m_saveAllQueue = std::move(kept);
    saveAllNext();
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
    m_openPageRows->stickGone(libraryId);
    LibraryEditSession *session = findSession(libraryId);
    if (!session || !(session->lockHeld() || session->dirty() || session->writing())) {
        return;
    }
    session->setStickPresent(false, QString());
    // A long save in the background (#371) that is writing: its row, and
    // then its line on the bar, say the stick went and what to do,
    // whatever page is up. No modal notice. One still waiting to start
    // writing waits for the stick to come back (#229): the notice, with
    // its question about the stick that returns, stays.
    if (session->writing() && barReportsSave(session->runningBackgroundTag()) && session->writeStarted()) {
        return;
    }
    // Its save just ended, failed, before the stick was reported gone,
    // and nothing was staged or discarded since: the line says it went,
    // and no notice is raised as well. Any other pull is not the save's
    // and gets the notice, the line left as it was (#371).
    if (!session->writing()) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (BackgroundResult &r : m_backgroundResults) {
            const bool sameStaged = restIsAllStaged(r)
                && std::all_of(r.rest.begin(), r.rest.end(), [](const auto &mine) { return !mine.expired(); });
            if (r.libraryId == libraryId && r.session == session && r.mayBePulled && sameStaged
                && now - r.endedAtMs < PulledAfterFailureMs) {
                r.mayBePulled = false;
                r.pulled = true;
                emit backgroundResultsChanged();
                emit stateChanged();
                return;
            }
        }
    }
    if (m_stickRemovedSession != session) {
        m_stickRemovedSession = session;
        emit stickRemovedSessionChanged();
    }
}

void EditSessionRegistry::onStickReturned(const QString &libraryId, const QString &identityStrength,
                                          const QString &mountPoint)
{
    m_pulledWrites.erase(libraryId);
    m_openPageRows->stickBack(libraryId, mountPoint);
    LibraryEditSession *session = findSession(libraryId);
    if (!session) {
        return;
    }
    session->setStickPresent(true, identityStrength, mountPoint);
    if (session == m_stickRemovedSession && session->carriesOnAfterReturn()) {
        // Its save carries on by itself (#229): no notice left to dismiss.
        acknowledgeStickReturned();
        return;
    }
    // The same stick, proven by its hardware identity, back where it was
    // (#232): nothing is left to ask, so the notice closes by itself and
    // the window says in a short note that it is back (and that the staged
    // changes are kept, if there are any). A
    // weaker identity, or another place, keeps the notice and its question.
    // So does a save cut off halfway: there is an interrupted save to
    // undo, and "the staged changes are still there" would hide it.
    // "Where it was" must be known: a session with no catalog paths has
    // only the mount point it opened at, and without either a stick at
    // another place would pass as back where it was.
    const QString place = !session->stickRoot().isEmpty() ? session->stickRoot() : session->mountPoint();
    const bool backWhereItWas = !place.isEmpty() && !mountPoint.isEmpty()
        && application::samePath(place.toStdString(), mountPoint.toStdString());
    if (session == m_stickRemovedSession && identityStrength == QLatin1String("hardware") && backWhereItWas
        && !session->stickBackElsewhere() && !session->writing() && !session->interruptedSave()) {
        // A session may only hold the lock with nothing staged; then the
        // notice must not promise staged changes.
        const QString label = session->stickLabel();
        const bool staged = session->dirty();
        acknowledgeStickReturned();
        emit stickReturnedQuietly(label, staged);
    }
}

QString EditSessionRegistry::writeWhenPulled(const QString &libraryId) const
{
    const auto it = m_pulledWrites.find(libraryId);
    return it == m_pulledWrites.end() ? QString() : it->second;
}

void EditSessionRegistry::dismissPulledWrite(const QString &libraryId)
{
    m_pulledWrites.erase(libraryId);
}

bool EditSessionRegistry::libraryPresent(const QString &libraryId) const
{
    if (!m_mediaController) {
        return true;  // no stick list to ask (tests)
    }
    const auto stick = m_mediaController->stickForLibraryId(libraryId);
    return stick.has_value() && stick->mounted;
}

void EditSessionRegistry::setQuitAfterSave(bool value)
{
    if (m_quitAfterSave == value) {
        return;
    }
    m_quitAfterSave = value;
    emit quitAfterSaveChanged();
    // The window stays open: Save All starts no more saves.
    if (!value && !m_saveAllQueue.empty()) {
        // The one running goes on; it is no longer Save All's.
        endSaveAll(nullptr, QString(), QString());
    }
}

void EditSessionRegistry::setQuitting(bool value)
{
    if (m_quitting == value) {
        return;
    }
    m_quitting = value;
    emit quittingChanged();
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


