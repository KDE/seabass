// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QObject>
#include <QQmlEngine>
#include <QString>

namespace seabass::gui
{

// The folder's files, with the roles the player's queue reads.
class FolderTrackListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS

public:
    using QAbstractListModel::QAbstractListModel;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
};

// Play Music From a Folder (#458): the audio files of one folder of this
// computer, for the player. Nothing in the folder is ever written.
class FolderPlayerController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::FolderTrackListModel *tracks READ tracks CONSTANT)

public:
    explicit FolderPlayerController(QObject *parent = nullptr);

    FolderTrackListModel *tracks() { return &m_tracks; }
    bool scanning() const { return false; }
    bool readingTags() const { return false; }
    void setSearchText(const QString &text);

    Q_INVOKABLE void openFolder(const QString &folderPath);
    Q_INVOKABLE void stop();
    Q_INVOKABLE void sortByColumn(const QString &field);

private:
    FolderTrackListModel m_tracks;
};

}  // namespace seabass::gui
