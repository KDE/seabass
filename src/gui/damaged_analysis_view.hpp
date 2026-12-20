// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>

#include <map>
#include <set>
#include <string>

namespace seabass::gui
{

// What is wrong with one track's analysis files (the files its waveform is
// drawn from): "damaged", "unreadable" or "missing" when one of them is
// broken (the worst of them, by that order of badness), or "" when they are
// sound, none is named (the track was never analysed), the format keeps its
// analysis in a database rather than files (Engine), or the stick is gone.
// The files are those the catalog rows of `filePath` name, read through the
// same check Library Health's scan uses (brokenAnlzFile). Reads the stick:
// not for the GUI thread. Nothing throws.
std::string analysisFileStateOf(const std::string &format, const std::string &libraryPath,
                                const std::string &filePath);

// For QML: analysisFileStateOf() of one track, from memory once checked.
// The first ask of a track answers "" and starts a check off the GUI
// thread; `revision` moves when an answer lands, so a binding that reads
// `revision` asks again, as DamagedAudioMarks' rows do. refresh() (Main.qml,
// after every save, and when a stick's contents were replaced) has every
// track checked again: a save rewrites analysis files, often at the same
// size within FAT32's two seconds of mtime.
class DamagedAnalysisMarks : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    explicit DamagedAnalysisMarks(QObject *parent = nullptr);
    ~DamagedAnalysisMarks() override;

    int revision() const { return m_revision; }

    // analysisFileStateOf() from memory: the state, or "". A first ask of a
    // track starts its check and answers "" until it lands.
    Q_INVOKABLE QString stateFor(const QString &format, const QString &libraryPath, const QString &filePath);
    // A save or a restore wrote to the stick, or its contents were replaced:
    // every track is checked again on its next ask.
    Q_INVOKABLE void refresh();

    int checksUnderwayForTesting() const { return static_cast<int>(m_checking.size()); }

signals:
    void revisionChanged();

private:
    struct Entry
    {
        QString state;
        QString libraryPath;
    };
    void startCheck(const QString &key, const QString &format, const QString &libraryPath, const QString &filePath);
    void forgetBelow(const QString &mountPoint);
    void bump();

    // All touched on the GUI thread only.
    std::map<QString, Entry> m_known;
    // Keys with a check under way, and keys to check again once their check
    // lands (a save happened meanwhile).
    std::set<QString> m_checking;
    std::set<QString> m_reread;
    // Moved for a stick that went away: a check begun before is dropped when
    // it lands, never kept for the next stick at that mount.
    std::map<QString, std::uint64_t> m_generation;
    int m_revision = 0;
};

}  // namespace seabass::gui
