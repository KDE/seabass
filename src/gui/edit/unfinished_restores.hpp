// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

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

    bool operator==(const UnfinishedRestore &) const = default;
};

// The unfinished restores Seabass knows of, kept on this machine so a
// half-restored stick is still known as one after Close, No or a restart.
// Without it, the usual next step after a cut-off restore, Update Backup,
// writes the half-restored stick over the very backup it came from.
//
// One JSON file, rewritten whole and atomically. A file that cannot be
// read is not overwritten: it is set aside under another name, logged,
// and the lookup that met it answers Unknown.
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
    // Every record, or nothing when the file exists and cannot be read
    // (then set aside).
    std::optional<std::vector<UnfinishedRestore>> readAll() const;
    bool writeAll(const std::vector<UnfinishedRestore> &all) const;
    bool writeFile(const std::vector<UnfinishedRestore> &all) const;

    QString m_path;
    mutable QString m_setAside;
};

}  // namespace seabass::gui
