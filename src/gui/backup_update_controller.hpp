// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "gui/async_request.hpp"
#include "gui/edit/backup_update_overview.hpp"

namespace seabass::gui
{

class QtProgressReporter;

// The overview of Update Backup Stick as one flat list: a header a group,
// then its rows, unless it is folded away. What is not compared comes last,
// and starts folded; there a note about many has a fold of its own.
class BackupUpdateListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS

public:
    enum Role {
        KindRole = Qt::UserRole + 1,  // "header", "row" or "note"
        GroupRole,                    // "ask", "newTracks", "playlists", "cues", "analysis", "details", "removed", "toldOnly",
                                      // "backupsOwn", "notCompared"
        CountRole,                    // header: its rows; a note that folds: how many it is about
        FoldedRole,                   // header, and a note that folds
        AboutRole,                    // row: "track", "details", "cues", "analysis", "playlist"
        TitleRole,                    // a note's text
        ArtistRole,
        LinesRole,                    // what is otherwise; a note: what it is about, unless folded
        LibrariesRole,                // formats
        DeclinedBeforeRole,
        ArtworkRole,                  // a track's cover, or a playlist's thumbnail; a url
        PlayRole,                     // a track: {onMain, format, sourceId, filePath, cues}
        CountsRole,                   // what is not compared: {tracks, playlists, libraries, more}; a note that folds has its own
    };

    explicit BackupUpdateListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setOverview(BackupUpdateOverview overview);
    const BackupUpdateOverview &overview() const { return m_overview; }
    void toggleFold(int row);

private:
    // `group`: into m_overview.groups, or their number for what is not
    // compared. `row`: -1 for the header.
    struct Line
    {
        std::size_t group = 0;
        int row = -1;
    };
    std::vector<Line> linesNow() const;
    QString groupName(std::size_t group) const;
    std::size_t rowsIn(std::size_t group) const;
    bool noteFolds(const Line &line) const;

    BackupUpdateOverview m_overview;
    std::set<std::size_t> m_folded;
    std::set<int> m_openNotes;  // of those that fold
    std::vector<Line> m_lines;
};

// Update Backup Stick (#348): what the main stick has otherwise than the
// stick it is backed up on. It reads both and writes neither.
class BackupUpdateController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // Both sticks were read and `rows` tells how they differ.
    Q_PROPERTY(bool compared READ compared NOTIFY comparedChanged)
    Q_PROPERTY(bool nothingToDo READ nothingToDo NOTIFY comparedChanged)
    // The backup stick knows what both had after its last update.
    Q_PROPERTY(bool hasNote READ hasNote NOTIFY comparedChanged)
    Q_PROPERTY(QString noteTrouble READ noteTrouble NOTIFY comparedChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString scanLabel READ scanLabel NOTIFY scanProgressChanged)
    Q_PROPERTY(seabass::gui::BackupUpdateListModel *rows READ rows CONSTANT)

public:
    explicit BackupUpdateController(QObject *parent = nullptr);
    ~BackupUpdateController() override;

    bool busy() const { return m_scan.busy(); }
    QString errorMessage() const { return m_errorMessage; }
    bool compared() const { return m_compared; }
    bool nothingToDo() const { return m_rows.overview().nothingToDo(); }
    bool hasNote() const { return m_rows.overview().hasNote; }
    QString noteTrouble() const { return QString::fromStdString(m_rows.overview().noteTrouble); }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString scanLabel() const { return m_scanLabel; }
    BackupUpdateListModel *rows() { return &m_rows; }

    // The library folders of the two sticks, as the stick list has them;
    // either of a stick's two may be empty. Starts over when one is read.
    Q_INVOKABLE void compare(const QString &mainRekordbox, const QString &mainEngine, const QString &backupRekordbox,
                             const QString &backupEngine);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void toggleFold(int row) { m_rows.toggleFold(row); }

signals:
    void busyChanged();
    void errorMessageChanged();
    void comparedChanged();
    void scanProgressChanged();

private:
    void setErrorMessage(const QString &message);
    void setOverview(BackupUpdateOverview overview, bool compared);
    void setScanProgress(int current, int total, const QString &label);
    std::shared_ptr<QtProgressReporter> makeReporter();

    BackupUpdateListModel m_rows;
    bool m_compared = false;
    QString m_errorMessage;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_scanLabel;
    // While both are read no save of either starts.
    std::shared_ptr<void> m_readMark;
    AsyncRequest<BackupUpdateOverview> m_scan;
};

}  // namespace seabass::gui
