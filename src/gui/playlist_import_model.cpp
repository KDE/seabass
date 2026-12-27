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
        return row.refusal.empty() && !row.alreadyOnStick
               && std::any_of(row.members.begin(), row.members.end(), [](const PlaylistImportMember &m) {
                      return m.plan.has_value();
                  });
    case RefusalRole:
        return QString::fromStdString(row.refusal);
    case TracksRole:
        return m_tracksOfRow[static_cast<std::size_t>(index.row())];
    case OutsideRole:
        return m_outsideOfRow[static_cast<std::size_t>(index.row())];
    case ProblemsRole:
        // The missing ones are counted as not found, once.
        return static_cast<int>(std::count_if(row.problems.begin(), row.problems.end(), [](const PlaylistImportProblem &p) {
            return p.match != domain::EntryMatch::Missing;
        }));
    case ClashRole:
        return !row.stickName.empty();
    case ClashIsFolderRole:
        return row.stickNodeIsFolder;
    case ClashSpelledTwoWaysRole:
        return row.stickSpelledTwoWays;
    case AnswerRole:
        return static_cast<int>(row.answer);
    case SecondNameRole:
        return QString::fromStdString(row.secondName);
    case AlreadyOnStickRole:
        return row.alreadyOnStick;
    case NothingToAddRole:
        return row.nothingToAdd;
    case NotFoundRole:
        return m_notFoundOfRow[static_cast<std::size_t>(index.row())];
    case GuessedRole:
    case GuessedFilesRole: {
        QStringList files;
        for (const PlaylistImportMember &member : row.members) {
            if (member.needsCheck && !member.outsideFolder && member.plan) {
                files << QString::fromStdString(member.path);
            }
        }
        return role == GuessedRole ? QVariant(static_cast<int>(files.size())) : QVariant(files.join(QLatin1Char('\n')));
    }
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
            {ClashSpelledTwoWaysRole, "clashSpelledTwoWays"},
            {AnswerRole, "answer"},
            {SecondNameRole, "secondName"},
            {AlreadyOnStickRole, "alreadyOnStick"},
            {NothingToAddRole, "nothingToAdd"},
            {NotFoundRole, "notFound"},
            {GuessedRole, "guessed"},
            {GuessedFilesRole, "guessedFiles"}};
}

void PlaylistImportModel::setLook(std::optional<PlaylistImportSection> section, const QString &refusal)
{
    beginResetModel();
    m_section = std::move(section);
    m_refusal = refusal;
    recount();
    endResetModel();
    emit changed();
}

void PlaylistImportModel::recount()
{
    m_counts = m_section ? m_section->counts() : PlaylistImportCounts{};
    m_outsideOfRow.clear();
    m_tracksOfRow.clear();
    m_notFoundOfRow.clear();
    m_outsideBytes = 0;
    if (!m_section) {
        return;
    }
    std::set<std::string> seen;
    for (const PlaylistImportRow &row : m_section->rows()) {
        int outside = 0;
        // A member the plan has no answer for is not taken: shown as not
        // found, never left out without a word.
        int tracks = 0;
        int notFound = static_cast<int>(std::count_if(row.problems.begin(), row.problems.end(),
                                                      [](const PlaylistImportProblem &p) {
                                                          return p.match == domain::EntryMatch::Missing;
                                                      }));
        for (const PlaylistImportMember &member : row.members) {
            (member.plan ? tracks : notFound) += 1;
            if (!member.outsideFolder) {
                continue;
            }
            ++outside;
            if (row.ticked && member.plan && seen.insert(member.path).second) {
                m_outsideBytes += static_cast<qint64>(member.plan->offered.file.fileSizeBytes);
            }
        }
        m_outsideOfRow.push_back(outside);
        m_tracksOfRow.push_back(tracks);
        m_notFoundOfRow.push_back(notFound);
    }
}

void PlaylistImportModel::refresh()
{
    recount();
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
    if (m_section->setOutsideTicked(ticked)) {
        refresh();
    }
}

bool PlaylistImportModel::ready() const
{
    return m_section && m_section->ready();
}

int PlaylistImportModel::outsideCount() const
{
    return m_counts.outsideFolder;
}

qint64 PlaylistImportModel::outsideBytes() const
{
    return m_outsideBytes;
}

bool PlaylistImportModel::outsideTicked() const
{
    return m_counts.outsideFolder > 0 && m_counts.outsideTicked == m_counts.outsideFolder;
}

}  // namespace seabass::gui
