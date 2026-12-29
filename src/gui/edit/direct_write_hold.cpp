// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/direct_write_hold.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

DirectWriteHold::~DirectWriteHold()
{
    release();
}

std::optional<DirectWriteHold::Refusal> DirectWriteHold::acquire(const QStringList &libraryIds,
                                                                 const QString &stickLabel,
                                                                 std::function<void()> retry,
                                                                 const QStringList &writePaths,
                                                                 const QStringList &expectedStrongIds, Kind kind,
                                                                 const QStringList &readOnlyIds,
                                                                 const QString &purpose, const QString &jobRoot,
                                                                 const QString &sourceRoot)
{
    release();
    m_kind = kind;
    auto *registry = EditSessionRegistry::instance();
    // One backup or restore at a time (#342): a second one, of any stick,
    // is refused with what runs and what to do next. The page's button
    // says the same before it is pressed (StickJobs.startRefusal).
    if (!purpose.isEmpty() && kind != Kind::Shared) {
        if (auto busy = registry->refuseSecondStickJob(libraryIds.value(0))) {
            m_refusedLibraryId = libraryIds.value(0);
            m_retry = nullptr;
            return Refusal{Refusal::Kind::HeldInProcess, {}, *busy};
        }
        // Nor while an import of this process writes to the job's stick
        // (#342): it holds the stick's .write.lock, which a backup or a
        // restore does not take. Before any lock or gate is taken.
        if (const QString importing = registry->importStartRefusal(purpose, jobRoot, libraryIds.value(0), stickLabel);
            !importing.isEmpty()) {
            m_refusedLibraryId = libraryIds.value(0);
            m_retry = nullptr;
            emit registry->directWriteRefused(m_refusedLibraryId, importing, QStringLiteral("held"));
            return Refusal{Refusal::Kind::HeldInProcess, {}, importing};
        }
    }
    for (int i = 0; i < libraryIds.size() && i < writePaths.size(); ++i) {
        const QString why = registry->writeRefusalFor(libraryIds[i], writePaths[i],
                                                      i < expectedStrongIds.size() ? expectedStrongIds[i] : QString());
        if (!why.isEmpty()) {
            m_refusedLibraryId = libraryIds[i];
            m_retry = nullptr;
            return Refusal{Refusal::Kind::NotTheStick, {}, why};
        }
    }
    // A job on a blank drive (a restore onto a stick with no library yet)
    // locks the drive under the id another Seabass reads off it, the
    // command line's included (#342): only this process's gate would know
    // otherwise.
    QStringList ids = libraryIds;
    if (!purpose.isEmpty() && kind != Kind::Shared && !jobRoot.isEmpty() && (ids.isEmpty() || ids.front().isEmpty())) {
        const QString drive = EditSessionRegistry::libraryIdReadFromMount(jobRoot);
        if (ids.isEmpty()) {
            ids.push_back(drive);
        } else {
            ids.front() = drive;
        }
    }
    for (int index = 0; index < ids.size(); ++index) {
        const QString &id = ids[index];
        if (id.isEmpty() || m_held.contains(id)) {
            continue;
        }
        const bool readOnly = readOnlyIds.contains(id);
        const bool hadMark = !registry->writeWhenPulled(id).isEmpty();
        // The job's purpose goes with every library of the hold, for the
        // wording: the first is the stick the job has, any other one it
        // reads from (a restore's archive), "<purpose>-source".
        // A backup's other library is the stick its archive is written to
        // (#371), "backup-archive", named as that stick, not as the one
        // backed up.
        const bool archiveStick = purpose == QLatin1String("backup") && index > 0;
        const QString purposeHere = purpose.isEmpty() ? QString()
            : index == 0                              ? purpose
            : archiveStick                            ? QStringLiteral("backup-archive")
                                                      : purpose + QStringLiteral("-source");
        const QString rootHere = index == 0 ? jobRoot : sourceRoot;
        const QString placeHere = index < writePaths.size() && !writePaths[index].isEmpty() ? writePaths[index] : rootHere;
        const QString labelHere = archiveStick ? pathToQString(pathFromQString(placeHere).filename()) : stickLabel;
        if (auto refusal = kind == Kind::Shared
                ? registry->enterSharedHold(id, labelHere)
                : registry->enterDirectWrite(id, labelHere, kind, !readOnly, purposeHere, rootHere)) {
            // Nothing ran: the locks taken so far wrote nothing either.
            releaseNothingWritten();
            m_refusedLibraryId = id;
            m_retry = std::move(retry);
            return refusal;
        }
        m_held.push_back(id);
        // What runs and where, for Eject of the stick (#371): the place the
        // write goes on this library's stick, or the job's root, and any
        // place setActivity() named.
        {
            QString activity = m_activity;
            if (activity == QLatin1String("clone") && index == 0 && ids.size() > 1) {
                activity = QStringLiteral("clone-source");
            }
            QStringList places = m_activityPlaces;
            if (!placeHere.isEmpty()) {
                places.prepend(placeHere);
            }
            const QString label = index < m_activityLabels.size() ? m_activityLabels[index]
                : index == 0 || archiveStick                      ? labelHere
                                                                  : QString();
            if (const quint64 token = registry->noteHoldActivity(id, activity, places, label)) {
                m_notes.emplace_back(id, token);
            }
        }
        if (readOnly) {
            m_readOnly.push_back(id);
        } else if (!hadMark && kind != Kind::Shared) {
            m_markAdded.push_back(id);
        }
    }
    // A hold of no library at all (a format of a blank drive) is noted by
    // the places setActivity() named, so Eject still names it (#371).
    if (m_held.isEmpty() && !m_activity.isEmpty() && !m_activityPlaces.isEmpty()) {
        if (const quint64 token = registry->noteHoldActivity(QString(), m_activity, m_activityPlaces,
                                                             m_activityLabels.value(0, stickLabel))) {
            m_notes.emplace_back(QString(), token);
        }
    }
    // A write to a stick another backup or restore has is refused, also one
    // with no library to lock (a blank drive being restored to), #402. After
    // the locks, so that a library the job holds is refused by the registry,
    // which names the stick as the job does.
    if (kind != Kind::Shared) {
        QStringList places = writePaths;
        places.push_back(jobRoot);
        for (const QString &place : places) {
            if (place.isEmpty()) {
                continue;
            }
            const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(place));
            if (!job) {
                continue;
            }
            QString name = stickLabel;
            if (name.isEmpty()) {
                name = pathToQString(pathFromQString(place).filename());
            }
            if (name.isEmpty()) {
                name = QStringLiteral("this stick");
            }
            const QString purposeOf = QString::fromStdString(job->purpose);
            const QString sentence = EditSessionRegistry::jobRefusalSentence(purposeOf, name, QStringLiteral("write"));
            const QString id = libraryIds.isEmpty() ? QString() : libraryIds.front();
            emit registry->directWriteRefused(id, sentence, QStringLiteral("held"));
            releaseNothingWritten();
            m_refusedLibraryId = id;
            m_retry = nullptr;
            return Refusal{Refusal::Kind::HeldInProcess, {}, sentence};
        }
        // Nor is anything read from a stick whose files another job replaces:
        // a restore from a backup on it would also keep it closed to readers
        // for as long as the restore runs (#623). Before this job holds it.
        if (const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(sourceRoot))) {
            QString name = pathToQString(pathFromQString(sourceRoot).filename());
            if (name.isEmpty()) {
                name = QStringLiteral("this stick");
            }
            const QString sentence = EditSessionRegistry::jobRefusalSentence(QString::fromStdString(job->purpose), name,
                                                                             QStringLiteral("restoreFrom"));
            const QString id = libraryIds.value(0);
            emit registry->directWriteRefused(id, sentence, QStringLiteral("held"));
            releaseNothingWritten();
            m_refusedLibraryId = id;
            m_retry = nullptr;
            return Refusal{Refusal::Kind::HeldInProcess, {}, sentence};
        }
        // A drive a backup writes its archive to, noted by its places
        // (#371): it may have no library whose lock would refuse this.
        for (const QString &place : places) {
            const auto [purposeOf, name] = registry->placeJobAt(place);
            if (purposeOf.isEmpty()) {
                continue;
            }
            const QString sentence = EditSessionRegistry::jobRefusalSentence(purposeOf, name, QStringLiteral("write"));
            const QString id = libraryIds.isEmpty() ? QString() : libraryIds.front();
            emit registry->directWriteRefused(id, sentence, QStringLiteral("held"));
            releaseNothingWritten();
            m_refusedLibraryId = id;
            m_retry = nullptr;
            m_jobPlaces.clear();
            return Refusal{Refusal::Kind::HeldInProcess, {}, sentence};
        }
    }
    if (!m_jobPlaces.isEmpty()) {
        if (const quint64 token = registry->noteHoldActivity(QString(), m_jobPlacesPurpose, m_jobPlaces,
                                                             m_jobPlacesLabel)) {
            m_notes.emplace_back(QString(), token);
        }
        m_jobPlaces.clear();
    }
    if (!purpose.isEmpty() && !jobRoot.isEmpty()) {
        m_job = infrastructure::holdStickForJob(pathFromQString(jobRoot), purpose.toStdString());
        // A restore replaces the stick's files under any reader: nothing on
        // it is read meanwhile either (#342). A backup only reads its
        // stick, and a restore's source stays readable.
        if (purpose == QLatin1String("restore")) {
            infrastructure::StickJobGate::instance().setReadsRefused(pathFromQString(jobRoot), true);
        }
    }
    if (!purpose.isEmpty() && !sourceRoot.isEmpty()) {
        m_sourceJob = infrastructure::holdStickForJob(pathFromQString(sourceRoot), purpose.toStdString() + "-source");
    }
    if (m_job.active()) {
        registry->announceStickJobChange();
    }
    m_refusedLibraryId.clear();
    m_retry = nullptr;
    return std::nullopt;
}

void DirectWriteHold::refuseReadsForCopyOnto(const QString &root)
{
    if (root.isEmpty()) {
        return;
    }
    m_job = infrastructure::holdStickForJob(pathFromQString(root), "clone");
    infrastructure::StickJobGate::instance().setReadsRefused(pathFromQString(root), true);
    EditSessionRegistry::instance()->announceStickJobChange();
}

void DirectWriteHold::release(bool succeeded)
{
    releaseAs(succeeded, false);
}

void DirectWriteHold::releaseNothingWritten()
{
    releaseAs(false, true);
}

void DirectWriteHold::releaseAs(bool succeeded, bool nothingWritten)
{
    // What this hold said it does goes before its locks (#371).
    for (const auto &[id, token] : m_notes) {
        EditSessionRegistry::instance()->forgetHoldActivity(id, token);
    }
    m_notes.clear();
    // First: the sticks are the job's no longer, whatever else is held.
    const bool hadJob = m_job.active();
    m_job.reset();
    m_sourceJob.reset();
    auto *registry = EditSessionRegistry::instance();
    if (hadJob) {
        registry->announceStickJobChange();
    }
    if (m_held.isEmpty()) {
        return;
    }
    for (const QString &id : m_held) {
        if (m_kind == Kind::Shared) {
            registry->leaveSharedHold(id);
        } else if (m_readOnly.contains(id)) {
            // Only read, so whatever the run's outcome it wrote nothing here.
            registry->leaveDirectWriteNothingWritten(id, false);
        } else if (nothingWritten) {
            registry->leaveDirectWriteNothingWritten(id, m_markAdded.contains(id));
        } else {
            registry->leaveDirectWrite(id, succeeded);
        }
    }
    m_held.clear();
    m_readOnly.clear();
    m_markAdded.clear();
}

void DirectWriteHold::retryLockedAction()
{
    std::function<void()> retry = std::move(m_retry);
    m_retry = nullptr;
    if (retry) {
        retry();
    }
}

}  // namespace seabass::gui
