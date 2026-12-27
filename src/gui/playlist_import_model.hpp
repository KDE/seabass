// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QQmlEngine>
#include <QString>

#include <optional>
#include <vector>

#include "gui/edit/playlist_import_section.hpp"

namespace seabass::gui
{

// The import's "Playlists found" dialog (#461): one row a playlist file
// of the look (lookForPlaylists), with its tick and, where the stick has
// a playlist or folder of its name, the answer to that. Reads only: what
// is imported is not staged from here yet.
class PlaylistImportModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Filled by TrackImportController; not constructible from QML")
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(bool ready READ ready NOTIFY changed)
    Q_PROPERTY(QString refusal READ refusal NOTIFY changed)
    // The tracks of the ticked playlists that are outside the offered
    // folders: how many, their bytes, and whether the box takes them.
    Q_PROPERTY(int outsideCount READ outsideCount NOTIFY changed)
    Q_PROPERTY(qint64 outsideBytes READ outsideBytes NOTIFY changed)
    Q_PROPERTY(bool outsideTicked READ outsideTicked NOTIFY changed)

public:
    enum Roles {
        NameRole = Qt::UserRole + 1,  // the name on the stick; empty while it asks
        WantedNameRole,
        FileRole,
        TickedRole,
        TickableRole,  // false for a refused file, no track the import can take, already on the stick
        RefusalRole,
        TracksRole,    // the files it names that the import can take (the plan has an answer for)
        OutsideRole,   // of them, outside the offered folders
        ProblemsRole,  // entries that are not one file (unsure, streams, nested); missing ones are NotFoundRole's
        ClashRole,     // the stick has a playlist or folder of its name
        ClashIsFolderRole,
        ClashSpelledTwoWaysRole,  // a library has its name stored two ways (#512): only a second one
        AnswerRole,    // 0 asks, 1 adds the missing tracks to it, 2 makes a second one
        SecondNameRole,
        AlreadyOnStickRole,
        NothingToAddRole,
        NotFoundRole,  // entries whose file is not there, and files the plan had no answer for
        GuessedRole,   // files found in another place than the playlist says (needsCheck), in the folder
        GuessedFilesRole,  // their paths, a line each
    };

    explicit PlaylistImportModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // What a look found; none, and the rows go.
    void setLook(std::optional<PlaylistImportSection> section, const QString &refusal = {});
    void clear() { setLook(std::nullopt); }
    const std::optional<PlaylistImportSection> &section() const { return m_section; }

    Q_INVOKABLE bool setTicked(int row, bool ticked);
    // AnswerRole's numbers.
    Q_INVOKABLE bool setAnswer(int row, int answer);
    Q_INVOKABLE void setOutsideTicked(bool ticked);

    int count() const;
    bool ready() const;
    QString refusal() const { return m_refusal; }
    int outsideCount() const;
    qint64 outsideBytes() const;
    bool outsideTicked() const;

signals:
    void changed();

private:
    // The counts and what each row shows, worked out once a change, not
    // per data() call.
    void recount();
    void refresh();

    std::optional<PlaylistImportSection> m_section;
    QString m_refusal;
    PlaylistImportCounts m_counts;
    std::vector<int> m_outsideOfRow;
    std::vector<int> m_tracksOfRow;
    std::vector<int> m_notFoundOfRow;
    qint64 m_outsideBytes = 0;
};

}  // namespace seabass::gui
