// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/playlist_import_model.hpp"

#include <algorithm>
#include <set>

namespace seabass::gui
{

PlaylistImportModel::PlaylistImportModel(QObject *parent) : QAbstractListModel(parent) {}

int PlaylistImportModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

int PlaylistImportModel::count() const
{
    return m_section ? static_cast<int>(m_section->rows().size()) : 0;
}

QVariant PlaylistImportModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= count()) {
        return {};
    }
    const PlaylistImportRow &row = m_section->rows()[static_cast<std::size_t>(index.row())];
    switch (role) {
    case NameRole:
        return QString::fromStdString(row.name);
    case WantedNameRole:
        return QString::fromStdString(row.wantedName);
    case FileRole:
        return QString::fromStdString(row.file);
    case TickedRole:
        return row.ticked;
    case TickableRole:
        return row.refusal.empty() && !row.members.empty() && !row.alreadyOnStick;
    case RefusalRole:
        return QString::fromStdString(row.refusal);
    case TracksRole:
        return static_cast<int>(row.members.size());
    case OutsideRole:
        return static_cast<int>(std::count_if(row.members.begin(), row.members.end(),
                                              [](const PlaylistImportMember &m) { return m.outsideFolder; }));
    case ProblemsRole:
        return static_cast<int>(row.problems.size());
    case ClashRole:
        return !row.stickName.empty();
    case ClashIsFolderRole:
        return row.stickNodeIsFolder;
    case AnswerRole:
        return static_cast<int>(row.answer);
    case SecondNameRole:
        return QString::fromStdString(row.secondName);
    case AlreadyOnStickRole:
        return row.alreadyOnStick;
    case NothingToAddRole:
        return row.nothingToAdd;
    default:
        return {};
    }
}

QHash<int, QByteArray> PlaylistImportModel::roleNames() const
{
    return {{NameRole, "name"},
            {WantedNameRole, "wantedName"},
            {FileRole, "file"},
            {TickedRole, "ticked"},
            {TickableRole, "tickable"},
            {RefusalRole, "refusal"},
            {TracksRole, "tracks"},
            {OutsideRole, "outside"},
            {ProblemsRole, "problems"},
            {ClashRole, "clash"},
            {ClashIsFolderRole, "clashIsFolder"},
            {AnswerRole, "answer"},
            {SecondNameRole, "secondName"},
            {AlreadyOnStickRole, "alreadyOnStick"},
            {NothingToAddRole, "nothingToAdd"}};
}

void PlaylistImportModel::setLook(std::optional<PlaylistImportSection> section, const QString &refusal)
{
    beginResetModel();
    m_section = std::move(section);
    m_refusal = refusal;
    endResetModel();
    emit changed();
}

void PlaylistImportModel::refresh()
{
    // A tick or an answer may change any row: the names, the clash rows'
    // second names, the counts.
    if (count() > 0) {
        emit dataChanged(index(0), index(count() - 1));
    }
    emit changed();
}

bool PlaylistImportModel::setTicked(int row, bool ticked)
{
    if (!m_section || row < 0 || !m_section->setPlaylistTicked(static_cast<std::size_t>(row), ticked)) {
        return false;
    }
    refresh();
    return true;
}

bool PlaylistImportModel::setAnswer(int row, int answer)
{
    if (!m_section || row < 0 || answer < static_cast<int>(StickClashAnswer::AddMissing)
        || answer > static_cast<int>(StickClashAnswer::NewName)
        || !m_section->setStickAnswer(static_cast<std::size_t>(row), static_cast<StickClashAnswer>(answer))) {
        return false;
    }
    refresh();
    return true;
}

void PlaylistImportModel::setOutsideTicked(bool ticked)
{
    if (!m_section) {
        return;
    }
    const std::vector<PlaylistImportRow> &rows = m_section->rows();
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (std::size_t m = 0; m < rows[r].members.size(); ++m) {
            if (rows[r].members[m].outsideFolder) {
                m_section->setMemberTicked(r, m, ticked);
            }
        }
    }
    refresh();
}

bool PlaylistImportModel::ready() const
{
    return m_section && m_section->ready();
}

int PlaylistImportModel::outsideCount() const
{
    return m_section ? m_section->counts().outsideFolder : 0;
}

qint64 PlaylistImportModel::outsideBytes() const
{
    if (!m_section) {
        return 0;
    }
    std::set<std::string> seen;
    qint64 bytes = 0;
    for (const PlaylistImportRow &row : m_section->rows()) {
        if (!row.ticked) {
            continue;
        }
        for (const PlaylistImportMember &member : row.members) {
            if (member.outsideFolder && member.plan && seen.insert(member.path).second) {
                bytes += static_cast<qint64>(member.plan->offered.file.fileSizeBytes);
            }
        }
    }
    return bytes;
}

bool PlaylistImportModel::outsideTicked() const
{
    if (!m_section) {
        return false;
    }
    const PlaylistImportCounts counts = m_section->counts();
    return counts.outsideFolder > 0 && counts.outsideTicked == counts.outsideFolder;
}

}  // namespace seabass::gui
