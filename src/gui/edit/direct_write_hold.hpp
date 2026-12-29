// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QStringList>

#include "gui/edit/edit_session_registry.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include <QVariantMap>

#include <memory>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace seabass::gui
{

// The edit lock a direct write operation (a full stick backup, a
// restore, a clone, a format) holds for its duration. One operation can
// touch more than one library at once (a clone reads the source stick,
// whose archive on disk it updates, and writes the target stick), so
// this holds a list and takes all or none. Also taken shared, by a task
// that only reads the stick for long (a recording being kept, #231).
//
// GUI thread only, like EditSessionRegistry.
class DirectWriteHold
{
public:
    DirectWriteHold() = default;
    ~DirectWriteHold();
    DirectWriteHold(const DirectWriteHold &) = delete;
    DirectWriteHold &operator=(const DirectWriteHold &) = delete;

    // The registry produces the refusal; this forwards it unchanged, so
    // there is one definition of what a refusal is and one place that
    // decides whether it has anything to show (Refusal::showsLockedDialog).
    using Refusal = EditSessionRegistry::Refusal;
    using Kind = EditSessionRegistry::HoldKind;

    // Takes the edit lock of every id (empty ids are skipped: a blank
    // drive has no library), each of `kind`, which says what it keeps out
    // of this process and is refused beside (EditSessionRegistry::HoldKind;
    // exclusive unless told otherwise, #170). On the first refusal every
    // lock taken so far is given back and the refusal is returned; nothing
    // is held, and since no write ran those locks leave no pulled-write
    // mark behind (releaseNothingWritten()).
    // `retry` is kept for retryLockedAction().
    // `writePaths` and `expectedStrongIds`, when given, pair with
    // `libraryIds` by index: where the write goes on that library's stick,
    // and the strong id of the stick the page read there
    // (EditSessionRegistry::strongStickIdentityAt at read time, empty when
    // it had none). Before any lock is taken, a stick there now with
    // another strong id refuses the write (writeRefusalFor), so a page
    // whose stick was pulled and another mounted in its place writes
    // nothing to that one. The locks are taken on `libraryIds` as given:
    // the key the library's edit session uses.
    std::optional<Refusal> acquire(const QStringList &libraryIds, const QString &stickLabel,
                                   std::function<void()> retry = {}, const QStringList &writePaths = {},
                                   const QStringList &expectedStrongIds = {}, Kind kind = Kind::Exclusive,
                                   const QStringList &readOnlyIds = {}, const QString &purpose = {},
                                   const QString &jobRoot = {}, const QString &sourceRoot = {});
    // `readOnlyIds`: the ids among `libraryIds` the run only reads (a clone
    // source, a stick whose backup archive is on the host): locked, but a
    // pull of that stick during the run is not reported as a pulled write.
    // `purpose` ("backup" or "restore") and `jobRoot`, the stick the job
    // has, whose library is the first of `libraryIds` (empty for a blank
    // drive) (#402): for as long as this holds, the stick is in StickJobGate,
    // so no cache, journal rollback or SQLite open for writing of this
    // process writes to it, a write hold or a Format of it is refused, and
    // so is Eject. `sourceRoot`, the stick the job reads from (a restore's
    // archive), is held as "<purpose>-source", and the other libraries of
    // the hold carry that purpose for the wording. A write hold whose
    // `writePaths` or `jobRoot` lie on a stick another job has is refused,
    // and so is a job whose `sourceRoot` does.
    // Let go of with the locks, also when the hold is destroyed (a throw,
    // a cancel, a page closed).
    // `succeeded`: the write is known to have finished well, so a pull
    // right after it says nothing about it (see writeWhenPulled()). Left
    // false when unknown or failed.
    void release(bool succeeded = false);
    // The run ended without writing anything (refused, never started): the
    // pulled-write mark stays as it was before the run, an earlier failed
    // write included.
    void releaseNothingWritten();
    bool held() const { return !m_held.isEmpty(); }
    // After acquire(), for a copy onto the stick at `root` (#623): it
    // replaces that stick's files under any reader, as a restore does, so
    // the player lets go of a song from there and nothing on it is read
    // until this hold is over. Its other stick stays readable. It is no
    // backup or restore: those may run beside it, on other sticks.
    void refuseReadsForCopyOnto(const QString &root);
    // Whether this hold has a stick in StickJobGate (a backup, a restore,
    // or the target of a copy).
    bool holdsStickJob() const { return m_job.active(); }

    // The locks held, handed to a new hold; this one holds none after.
    // For a write that outlives the page that started it: the page goes,
    // the write and its locks do not (see detached_write.hpp).
    std::unique_ptr<DirectWriteHold> handOver()
    {
        auto next = std::make_unique<DirectWriteHold>();
        next->m_held = std::move(m_held);
        next->m_kind = m_kind;
        next->m_readOnly = std::move(m_readOnly);
        next->m_markAdded = std::move(m_markAdded);
        next->m_job = std::move(m_job);
        next->m_sourceJob = std::move(m_sourceJob);
        next->m_activity = m_activity;
        next->m_activityPlaces = m_activityPlaces;
        next->m_activityLabels = m_activityLabels;
        next->m_notes = std::move(m_notes);
        m_notes.clear();
        m_held.clear();
        m_readOnly.clear();
        m_markAdded.clear();
        return next;
    }

    // What the hold is for, so that Eject of its stick says what runs and
    // what to do next (EditSessionRegistry::holdEjectSentence, #371).
    // Cancellable, so Eject also says "cancel it first": "clone" (the first
    // library is the source, the others the target), "speedTest",
    // "keepRecording", "matching", "engineLibrary", "recordings". Not
    // cancellable, so only when: "format", "repair". Empty says only that
    // Seabass writes. A backup's or a restore's `purpose` says it for them.
    // `places`: where on the stick the hold works, for a hold whose
    // acquire() names no write path (a format names its mount points).
    // `labels`, by library index: the name of each library's stick when
    // the stick list has none (a clone's target is not its source). Set
    // before acquire(); kept for the next one.
    void setActivity(const QString &activity, const QStringList &places = {}, const QStringList &labels = {})
    {
        m_activity = activity;
        m_activityPlaces = places;
        m_activityLabels = labels;
    }

    // A drive the job also writes to, held by its places alone (#371): a
    // backup's archive drive, which may have no library to lock (a blank
    // stick, a plain USB disk) or share its id with the stick backed up (a
    // twin after an exact clone). Noted as `purpose` at `places` (mount
    // point and whole disk) under `label`, so Eject, Format and a write
    // there wait until this hold goes. For the next acquire() only.
    void setJobPlaces(const QString &purpose, const QStringList &places, const QString &label)
    {
        m_jobPlacesPurpose = purpose;
        m_jobPlaces = places;
        m_jobPlacesLabel = label;
    }

    // The library id the last acquire() was refused on.
    QString refusedLibraryId() const { return m_refusedLibraryId; }

    // Re-runs the action the last refusal stopped (after the user chose
    // "Remove Lock"). No-op without one.
    void retryLockedAction();

private:
    void releaseAs(bool succeeded, bool nothingWritten);

    QStringList m_held;
    QStringList m_readOnly;   // of m_held: only read, never latched
    QStringList m_markAdded;  // of m_held: this hold latched a mark that was not there
    Kind m_kind = Kind::Exclusive;  // of every lock in m_held
    QString m_refusedLibraryId;
    QString m_activity;  // see setActivity()
    QStringList m_activityPlaces;
    QStringList m_activityLabels;
    QString m_jobPlacesPurpose;  // see setJobPlaces()
    QStringList m_jobPlaces;
    QString m_jobPlacesLabel;
    // The notes this hold made, library id and token (noteHoldActivity).
    std::vector<std::pair<QString, quint64>> m_notes;
    std::function<void()> m_retry;
    infrastructure::StickJobGate::Scope m_job;
    infrastructure::StickJobGate::Scope m_sourceJob;  // the stick the job reads from, see acquire()
};

}  // namespace seabass::gui
