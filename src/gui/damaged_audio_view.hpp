// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>

#include <string>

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

}  // namespace seabass::gui
