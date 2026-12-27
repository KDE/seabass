// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "folder_player_controller.hpp"

namespace seabass::gui
{

int FolderTrackListModel::rowCount(const QModelIndex &) const
{
    return 0;
}

QVariant FolderTrackListModel::data(const QModelIndex &, int) const
{
    return {};
}

FolderPlayerController::FolderPlayerController(QObject *parent) : QObject(parent) {}

void FolderPlayerController::setSearchText(const QString &) {}

void FolderPlayerController::openFolder(const QString &) {}

void FolderPlayerController::stop() {}

void FolderPlayerController::sortByColumn(const QString &) {}

}  // namespace seabass::gui
