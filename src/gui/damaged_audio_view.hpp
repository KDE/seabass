// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantMap>

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "gui/async_request.hpp"

namespace seabass::gui
{

// What Seabass said of a track's damaged audio when it analysed it, read
// back for the track's details from the stick's analysis ledger
// (damagedAudio, analysis_ledger_file.hpp) by the track's file, keyed as
// the ledger keys it (normalizedPathKey of its stick-relative path).
//
// The ledger is read once per stick and kept, only its tracks with
// something said, until the file changes (its size or time): a track
// shown after that is a look-up. A 20,000-track ledger is some 8 MB of
// text, 2 MB on the stick; reading and checking it takes a moment, once,
// off the GUI thread, and what is kept is a line or two of it.
//
// The sentence (damagedAudioSentence()), or empty: nothing said, nothing
// known (a ledger that cannot be read, a track it has no entry for, an
// analysis whose decoder could not tell), or said of a grid the library
// shown does not hold. `format` is the library the details show
// ("rekordbox", "onelibrary", "engine"): the remark is about the grid
// made from that decode, so it is shown only where the ledger records
// that library still holds Seabass's grid (its rekordboxGrid, which
// rekordbox's two libraries share, or its engineGrid), and not after
// Restore original analysis gave that library its own back. Reads the
// stick: not for the GUI thread. Nothing throws.
std::string damagedAudioRemarkOf(const std::string &format, const std::string &libraryPath,
                                 const std::string &filePath);

// How many times a stick's ledger was read in this process, for the test
// that one read serves every look-up until the file changes.
int damagedAudioLedgerReadsForTesting();
// For a test: while held, a read that has read a ledger does not hand it
// back until released, so a test can act while it is under way.
void holdDamagedAudioLedgerReadsForTesting(bool hold);
// How many reads are waiting there.
int damagedAudioLedgerReadsHeldForTesting();

// One stick's ledger as read: what the details and the rows look up.
struct DamagedAudioLedgerRead;

// For QML: damagedAudioRemarkOf() of the track shown, off the GUI
// thread. request() starts a read (a new track supersedes the one
// before), release() drops it. Empty until an answer.
class DamagedAudioView : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString remark READ remark NOTIFY changed)

public:
    explicit DamagedAudioView(QObject *parent = nullptr);

    QString remark() const { return m_remark; }

    Q_INVOKABLE void request(const QString &format, const QString &libraryPath, const QString &filePath);
    Q_INVOKABLE void release();

signals:
    void changed();

private:
    void take(const QString &remark);

    QString m_remark;
    QString m_key;
    AsyncRequest<std::string> m_request{this, nullptr};
};

// For the track rows, one for the whole app: the badge on a track's cover
// (PlayableCover) asks remarkFor() with its row's library and file, and a
// waveform view asks marksFor() with the track it shows. The answer comes
// from memory, the same as damagedAudioRemarkOf() would give, and never
// touches the stick: a stick not read yet answers "" at once and starts
// one read of its ledger off the GUI thread, shared with the details (the
// same cache), and `revision` moves when it is in so the rows ask again.
// A save rewrites the ledger: refresh() (Main.qml, after every save; and
// when a stick's contents were replaced) has the rows ask again, and each
// stick asked for is read once more off the GUI thread (whatever its
// file's size and time: a rewrite can keep both on FAT32), a read under
// way followed by another, and its rows redrawn only if it says something
// else. A stick that goes away is forgotten, and a read of it still under
// way is dropped when it ends.
class DamagedAudioMarks : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    explicit DamagedAudioMarks(QObject *parent = nullptr);
    ~DamagedAudioMarks() override;

    int revision() const { return m_revision; }

    // damagedAudioRemarkOf() from memory: the sentence, or "".
    Q_INVOKABLE QString remarkFor(const QString &format, const QString &libraryPath, const QString &filePath);
    // The same, with where (#197): {"remark", "damagedAtMs",
    // "unreadableFromMs"}, the times in ms of the decoded audio, or -1
    // where nothing is said of them. A waveform draws the mark from these.
    Q_INVOKABLE QVariantMap marksFor(const QString &format, const QString &libraryPath, const QString &filePath);
    Q_INVOKABLE void refresh();

    int checksUnderwayForTesting() const { return static_cast<int>(m_checking.size()); }

signals:
    void revisionChanged();

private:
    // The stick's read asked for and the file's key in its ledger; a null
    // read for a stick not read yet (its check is under way) or a file off
    // every stick.
    std::pair<std::shared_ptr<const DamagedAudioLedgerRead>, std::string> lookup(const QString &libraryPath,
                                                                                  const QString &filePath);
    void check(const std::string &root);
    void take(const std::string &root, std::shared_ptr<const DamagedAudioLedgerRead> read);
    void forgetBelow(const QString &mountPoint);
    void bump();

    // Each stick asked for, as last read (null: no ledger there).
    std::map<std::string, std::shared_ptr<const DamagedAudioLedgerRead>> m_known;
    // Sticks to check again on their next look-up, or once their read
    // under way is in (after refresh()).
    std::set<std::string> m_stale;
    // Sticks whose next check reads the ledger whatever its size and time.
    std::set<std::string> m_reread;
    std::set<std::string> m_checking;
    // Moved for a stick that went away: a read begun before is dropped.
    std::map<std::string, std::uint64_t> m_generation;
    int m_revision = 0;
};

}  // namespace seabass::gui
