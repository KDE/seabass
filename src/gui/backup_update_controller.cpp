// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/backup_update_controller.hpp"

#include <QVariantMap>

#include <algorithm>
#include <utility>

#include "application/path_key.hpp"
#include "application/stick_identity.hpp"
#include "gui/cue_variants.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/sticks_compared.hpp"
#include "gui/local_file_url.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/playlist_thumbnail_provider.hpp"
#include "gui/qt_path.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/stick_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

QString nameOf(BackupUpdateGroup::Kind kind)
{
    switch (kind) {
    case BackupUpdateGroup::Kind::Ask:
        return QStringLiteral("ask");
    case BackupUpdateGroup::Kind::NewTracks:
        return QStringLiteral("newTracks");
    case BackupUpdateGroup::Kind::Playlists:
        return QStringLiteral("playlists");
    case BackupUpdateGroup::Kind::Cues:
        return QStringLiteral("cues");
    case BackupUpdateGroup::Kind::Analysis:
        return QStringLiteral("analysis");
    case BackupUpdateGroup::Kind::Details:
        return QStringLiteral("details");
    case BackupUpdateGroup::Kind::Removed:
        return QStringLiteral("removed");
    case BackupUpdateGroup::Kind::ToldOnly:
        return QStringLiteral("toldOnly");
    case BackupUpdateGroup::Kind::BackupsOwn:
        return QStringLiteral("backupsOwn");
    }
    return {};
}

QString nameOf(BackupUpdateRow::About about)
{
    switch (about) {
    case BackupUpdateRow::About::Track:
        return QStringLiteral("track");
    case BackupUpdateRow::About::Details:
        return QStringLiteral("details");
    case BackupUpdateRow::About::Cues:
        return QStringLiteral("cues");
    case BackupUpdateRow::About::Analysis:
        return QStringLiteral("analysis");
    case BackupUpdateRow::About::Playlist:
        return QStringLiteral("playlist");
    }
    return {};
}

QString nameOf(const application::StickIdentity &stick, const QString &root)
{
    return stick.label.empty() ? QStringLiteral("The stick at ") + root : QString::fromStdString(stick.label);
}

QStringList textsOf(const std::vector<std::string> &texts, std::size_t most)
{
    QStringList list;
    for (std::size_t i = 0; i < std::min(texts.size(), most); ++i) {
        list << QString::fromStdString(texts[i]);
    }
    if (texts.size() > most) {
        list << QStringLiteral("and %1 more").arg(texts.size() - most);
    }
    return list;
}

QString thumbnailOf(const std::vector<std::string> &covers)
{
    QStringList urls;
    for (const std::string &cover : covers) {
        urls << toLocalFileUrl(cover);
    }
    const QString id = PlaylistThumbnailProvider::idForCovers(urls);
    return id.isEmpty() ? QString() : QStringLiteral("image://playlist-thumb/") + id;
}

// A doubt can be about every track of a stick. More than a few are counted,
// and named once the DJ opens it.
constexpr std::size_t kNamesUnfolded = 3;
constexpr std::size_t kNamesShown = 200;

QVariantMap countsOf(const BackupUpdateNoteCount &count)
{
    return {{QStringLiteral("tracks"), static_cast<int>(count.tracks)},
            {QStringLiteral("playlists"), static_cast<int>(count.playlists)},
            {QStringLiteral("libraries"), static_cast<int>(count.libraries)},
            {QStringLiteral("more"), count.more}};
}

}  // namespace

BackupUpdateListModel::BackupUpdateListModel(QObject *parent) : QAbstractListModel(parent) {}

int BackupUpdateListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_lines.size());
}

QString BackupUpdateListModel::groupName(std::size_t group) const
{
    return group < m_overview.groups.size() ? nameOf(m_overview.groups[group].kind) : QStringLiteral("notCompared");
}

std::size_t BackupUpdateListModel::rowsIn(std::size_t group) const
{
    return group < m_overview.groups.size() ? m_overview.groups[group].rows.size() : m_overview.notCompared.size();
}

bool BackupUpdateListModel::noteFolds(const Line &line) const
{
    return line.row >= 0 && line.group >= m_overview.groups.size()
        && m_overview.notCompared[static_cast<std::size_t>(line.row)].names.size() > kNamesUnfolded;
}

QVariant BackupUpdateListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= static_cast<int>(m_lines.size())) {
        return {};
    }
    const Line &line = m_lines[static_cast<std::size_t>(index.row())];
    if (role == GroupRole) {
        return groupName(line.group);
    }
    if (line.row < 0) {
        switch (role) {
        case KindRole:
            return QStringLiteral("header");
        case CountRole:
            return static_cast<int>(rowsIn(line.group));
        case FoldedRole:
            return m_folded.contains(line.group);
        case CountsRole:
            return line.group < m_overview.groups.size() ? QVariant() : countsOf(m_overview.notComparedCount);
        }
        return {};
    }
    const auto at = static_cast<std::size_t>(line.row);
    if (line.group >= m_overview.groups.size()) {
        const BackupUpdateNote &note = m_overview.notCompared[at];
        const bool folds = noteFolds(line);
        const bool folded = folds && !m_openNotes.contains(line.row);
        switch (role) {
        case KindRole:
            return QStringLiteral("note");
        case TitleRole:
            return QString::fromStdString(note.text);
        case CountRole:
            return folds ? QVariant(static_cast<int>(note.names.size())) : QVariant();
        case FoldedRole:
            return folds ? QVariant(folded) : QVariant();
        case CountsRole:
            return !folds ? QVariant()
                : countsOf(note.ofPlaylists ? BackupUpdateNoteCount{.playlists = note.names.size()}
                                            : BackupUpdateNoteCount{.tracks = note.names.size()});
        case LinesRole:
            return folded ? QStringList() : textsOf(note.names, kNamesShown);
        }
        return {};
    }
    const BackupUpdateRow &row = m_overview.groups[line.group].rows[at];
    switch (role) {
    case KindRole:
        return QStringLiteral("row");
    case AboutRole:
        return nameOf(row.about);
    case TitleRole:
        return QString::fromStdString(row.title);
    case ArtistRole:
        return QString::fromStdString(row.artist);
    case LinesRole:
        return textsOf(row.lines, row.lines.size());
    case LibrariesRole:
        return textsOf(row.libraries, row.libraries.size());
    case DeclinedBeforeRole:
        return row.declinedBefore;
    case ArtworkRole:
        return row.about == BackupUpdateRow::About::Playlist ? thumbnailOf(row.covers) : toLocalFileUrl(row.artworkPath);
    case PlayRole:
        return QVariantMap{{QStringLiteral("onMain"), row.onMain},
                           {QStringLiteral("format"), QString::fromStdString(row.format)},
                           {QStringLiteral("sourceId"), QString::fromStdString(row.sourceId)},
                           {QStringLiteral("filePath"), QString::fromStdString(row.filePath)},
                           {QStringLiteral("cues"), cuesToVariant(row.cues)}};
    }
    return {};
}

QHash<int, QByteArray> BackupUpdateListModel::roleNames() const
{
    return {
        {KindRole, "kind"},
        {GroupRole, "group"},
        {CountRole, "count"},
        {FoldedRole, "folded"},
        {AboutRole, "about"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {LinesRole, "lines"},
        {LibrariesRole, "libraries"},
        {DeclinedBeforeRole, "declinedBefore"},
        {ArtworkRole, "artwork"},
        {PlayRole, "play"},
        {CountsRole, "counts"},
    };
}

std::vector<BackupUpdateListModel::Line> BackupUpdateListModel::linesNow() const
{
    std::vector<Line> lines;
    for (std::size_t group = 0; group <= m_overview.groups.size(); ++group) {
        const std::size_t rows = rowsIn(group);
        if (rows == 0) {
            continue;
        }
        lines.push_back({group, -1});
        if (!m_folded.contains(group)) {
            for (std::size_t row = 0; row < rows; ++row) {
                lines.push_back({group, static_cast<int>(row)});
            }
        }
    }
    return lines;
}

void BackupUpdateListModel::setOverview(BackupUpdateOverview overview)
{
    beginResetModel();
    m_overview = std::move(overview);
    m_folded = {m_overview.groups.size()};
    m_openNotes.clear();
    m_lines = linesNow();
    endResetModel();
}

void BackupUpdateListModel::toggleFold(int row)
{
    if (row < 0 || row >= static_cast<int>(m_lines.size())) {
        return;
    }
    if (const Line &line = m_lines[static_cast<std::size_t>(row)]; line.row >= 0) {
        if (noteFolds(line)) {
            if (m_openNotes.erase(line.row) == 0) {
                m_openNotes.insert(line.row);
            }
            emit dataChanged(index(row), index(row), {FoldedRole, LinesRole});
        }
        return;
    }
    const std::size_t group = m_lines[static_cast<std::size_t>(row)].group;
    const int rows = static_cast<int>(rowsIn(group));
    if (m_folded.contains(group)) {
        beginInsertRows({}, row + 1, row + rows);
        m_folded.erase(group);
        m_lines = linesNow();
        endInsertRows();
    } else {
        beginRemoveRows({}, row + 1, row + rows);
        m_folded.insert(group);
        m_lines = linesNow();
        endRemoveRows();
    }
    emit dataChanged(index(row), index(row), {FoldedRole});
}

BackupUpdateController::BackupUpdateController(QObject *parent)
    : QObject(parent), m_scan(this, [this] { emit busyChanged(); })
{
}

BackupUpdateController::~BackupUpdateController() = default;

void BackupUpdateController::compare(const QString &mainRekordbox, const QString &mainEngine,
                                     const QString &backupRekordbox, const QString &backupEngine)
{
    const QString mainLibrary = mainRekordbox.isEmpty() ? mainEngine : mainRekordbox;
    const QString backupLibrary = backupRekordbox.isEmpty() ? backupEngine : backupRekordbox;
    // What is shown is of the sticks as they were.
    m_scan.cancel();
    m_readMark.reset();
    setErrorMessage({});
    setOverview({}, false);
    setScanProgress(0, 0, {});
    if (mainLibrary.isEmpty() || backupLibrary.isEmpty()) {
        setErrorMessage(QStringLiteral("A stick without a library cannot be compared."));
        return;
    }
    const QString mainRoot = stickRootOf(mainLibrary);
    const QString backupRoot = stickRootOf(backupLibrary);
    if (application::samePath(mainRoot.toStdString(), backupRoot.toStdString())) {
        setErrorMessage(QStringLiteral("This is one stick. Choose another one to compare it with."));
        return;
    }
    auto *registry = EditSessionRegistry::instance();
    for (const auto &[library, root] : {std::pair(mainLibrary, mainRoot), std::pair(backupLibrary, backupRoot)}) {
        const QString refusal = registry->compareRefusal(registry->libraryIdForPath(library), root);
        if (!refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
    }
    // Held by the worker too: it goes once nothing reads the sticks.
    m_readMark = registry->holdLibraryReads(QStringList{mainRoot, backupRoot}, QString(), QString(), QString(),
                                            EditSessionRegistry::LibraryReader::BackupCompare);
    // The strong id tells whether it is still the same two sticks at the end:
    // one pulled and another put in its place reads like a changed one.
    const auto idsNow = [mainRoot, backupRoot] {
        auto *sticks = EditSessionRegistry::instance();
        return std::pair(sticks->strongStickIdentityAt(mainRoot), sticks->strongStickIdentityAt(backupRoot));
    };
    const application::StickIdentity mainStick = registry->stickIdentityAt(mainRoot);
    const application::StickIdentity backupStick = registry->stickIdentityAt(backupRoot);
    auto reporter = makeReporter();
    m_scan.restartOnSticks(
        mainLibrary + QLatin1Char('\n') + backupLibrary, QStringList{mainRoot, backupRoot},
        [mainPath = pathToUtf8(pathFromQString(mainLibrary)), backupPath = pathToUtf8(pathFromQString(backupLibrary)),
         mainStick, backupStick,
         readMark = m_readMark, reporter](application::CancellationToken cancel) {
            return backupUpdateOverview(compareTwoSticks(mainPath, mainStick, backupPath, backupStick, *reporter, cancel));
        },
        {
            [this, idsNow, before = idsNow(), mainName = nameOf(mainStick, mainRoot),
             backupName = nameOf(backupStick, backupRoot)](BackupUpdateOverview &&overview) {
                m_readMark.reset();
                if (const auto now = idsNow(); now != before) {
                    setErrorMessage(QStringLiteral("%1 was removed while it was being read. Compare again.")
                                        .arg(now.first != before.first ? mainName : backupName));
                    return;
                }
                setOverview(std::move(overview), true);
            },
            [this](const QString &message) {
                m_readMark.reset();
                setErrorMessage(message);
            },
            [this] { m_readMark.reset(); },
        });
}

void BackupUpdateController::cancel()
{
    m_scan.cancel();
}

void BackupUpdateController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

void BackupUpdateController::setOverview(BackupUpdateOverview overview, bool compared)
{
    m_rows.setOverview(std::move(overview));
    m_compared = compared;
    emit comparedChanged();
}

void BackupUpdateController::setScanProgress(int current, int total, const QString &label)
{
    m_scanCurrent = current;
    m_scanTotal = total;
    m_scanLabel = label;
    emit scanProgressChanged();
}

std::shared_ptr<QtProgressReporter> BackupUpdateController::makeReporter()
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            setScanProgress(0, total, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setScanProgress(m_scanCurrent, m_scanTotal, label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal, m_scanLabel);
        }
    });
    return reporter;
}

}  // namespace seabass::gui
