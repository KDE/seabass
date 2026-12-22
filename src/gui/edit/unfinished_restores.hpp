// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <vector>

namespace seabass::gui
{

// One restore onto a stick that has not ended complete (#232): written
// before the restore's first write, removed when a restore of that stick
// ends complete, when the stick is formatted, or when the user chooses to
// leave the stick as it is.
struct UnfinishedRestore
{
    // The stick's strong identity (strongStickIdentityAt): the key.
    QString strongId;
    QString stickLabel;
    // The backup restored, and its size and modification time when the
    // restore began: the same path holding other contents is another
    // backup.
    QString archivePath;
    qint64 archiveSize = -1;
    qint64 archiveModifiedMs = -1;
    QString backupName;
    bool exact = false;
    QString startedUtc;
    // Empty while the restore runs, or when it was cut off with no word
    // (a crash, a power cut).
    QString stoppedUtc;
    // The restore ran to its end, but files could not be put back
    // (filesMissed of them; 0 when the count is not known).
    bool endedWithProblems = false;
    qint64 filesMissed = 0;

    bool operator==(const UnfinishedRestore &) const = default;
};

// The unfinished restores Seabass knows of, kept on this machine so a
// half-restored stick is still known as one after Close, No or a restart.
// Without it, the usual next step after a cut-off restore, Update Backup,
// writes the half-restored stick over the very backup it came from.
//
// One JSON file, rewritten whole and atomically, each change under a
// lock file so two Seabass runs do not lose one another's record. A file
// that cannot be read is not overwritten: it is set aside under another
// name, logged, and every lookup of a stick it may name answers Unknown
// while the set-aside file is there.
class UnfinishedRestoreStore
{
public:
    // appDataDirectory()/"unfinished-restores.json".
    UnfinishedRestoreStore();
    // A test's own file.
    explicit UnfinishedRestoreStore(QString path);

    QString path() const { return m_path; }

    enum class Lookup { None, Found, Unknown };
    struct Result
    {
        Lookup lookup = Lookup::None;
        UnfinishedRestore restore;
    };
    // The record for `strongId`. Unknown when the file could not be read
    // (it is set aside now) or when `strongId` is empty.
    Result find(const QString &strongId) const;

    // Writes `restore` in place of any record for its stick. False when it
    // could not be written, or when the stick has no strong identity.
    bool put(const UnfinishedRestore &restore) const;
    // Sets the stop time of the record for `strongId`, if there is one.
    bool markStopped(const QString &strongId, const QString &stoppedUtc) const;
    // Removes the record for `strongId`. True when there is none now.
    bool remove(const QString &strongId) const;

    // Where a file that could not be read was set aside, the last time one
    // was met; empty when none was.
    QString setAsidePath() const { return m_setAside; }

    // Called after every write of the file, from the writing thread. The
    // edit-session registry installs one so a stick's card can say when its
    // restore did not finish; nothing is called when none is installed.
    static void setChangeListener(std::function<void()> listener);

private:
    // What the file holds. After a file that could not be read was set
    // aside, the new one names it (setAside), and lists the sticks known
    // since (known: their record was written or removed after it): any
    // other stick may be named in the set-aside file, so it is Unknown,
    // for every reader and after a restart, while that file is there.
    struct State
    {
        std::vector<UnfinishedRestore> restores;
        QString setAside;
        QStringList known;
    };
    // The file as it is, or nothing when it exists and cannot be read
    // (set aside when it opened but did not parse; left in place when it
    // did not open, as it may be whole). Called with the lock held.
    std::optional<State> readState() const;
    bool writeState(const State &state) const;
    // Tells the change listener, once the lock is let go, of a write.
    void tellIfWritten() const;
    Result findLocked(const QString &strongId) const;
    bool putLocked(const UnfinishedRestore &restore) const;
    bool markStoppedLocked(const QString &strongId, const QString &stoppedUtc) const;
    bool removeLocked(const QString &strongId) const;
    bool writeFile(const State &state) const;
    // A stick's record was written or removed: it is known again.
    static void noteKnown(State &state, const QString &strongId);

    QString m_path;
    mutable QString m_setAside;
};

}  // namespace seabass::gui
