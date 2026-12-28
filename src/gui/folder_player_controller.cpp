// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "folder_player_controller.hpp"

#include <QVariantList>

#include <algorithm>
#include <chrono>
#include <exception>
#include <numeric>
#include <optional>
#include <utility>

#include "application/path_key.hpp"
#include "gui/local_file_url.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/paths/online_only.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

namespace seabass::gui
{

namespace
{

// The player's own additions to the extensions the walk knows. That list
// also decides what Clean Up may delete, so it does not grow for this.
const std::vector<std::string> &playedHereToo()
{
    static const std::vector<std::string> extensions{".opus"};
    return extensions;
}

// Tags land this many files at a time, or as many as a slow drive gives in
// this time, so a list fills in steadily on either.
constexpr std::size_t TagBatchFiles = 256;
constexpr std::chrono::milliseconds TagBatchTime{400};

// Rows that come in between go in one by one up to this many runs. The
// player looks its row up again after each, so beyond it the list is
// taken as new.
constexpr std::size_t MostInsertedRuns = 16;

FolderPlayerController::Scan scanFolder(const std::string &folder, const application::CancellationToken &cancel)
{
    namespace cleanup = infrastructure::cleanup;
    // A link as the folder itself is the person's own choice; links below
    // it are not followed, so none can lead round in a circle.
    cleanup::ImportFileWalkResult walked =
        cleanup::walkImportFiles(folder, cancel, cleanup::LinkedRoot::Follow, playedHereToo(),
                                 cleanup::CloudEntries::List);
    FolderPlayerController::Scan scan;
    scan.opened = walked.tree.directoriesVisited > walked.tree.foldersDenied;
    scan.incomplete = walked.tree.incomplete || walked.tree.foldersDenied > 0;
    scan.linksLeftOut = walked.tree.linksLeftOut;
    std::vector<std::pair<std::string, FolderTrack>> found;
    found.reserve(walked.tree.files.size());
    for (const application::AudioFileOnDisk &file : walked.tree.files) {
        cancel.throwIfCancelled();
        FolderTrack track = folderTrackFor(file.filePath);
        // What a Mac puts beside a file on a drive of another system: no music.
        if (track.fileName.startsWith(QLatin1String("._"))) {
            continue;
        }
        found.emplace_back(application::foldedText(file.filePath), std::move(track));
    }
    std::sort(found.begin(), found.end(), [](const auto &a, const auto &b) {
        return a.first != b.first ? a.first < b.first : a.second.filePath < b.second.filePath;
    });
    scan.tracks.reserve(found.size());
    for (auto &[key, track] : found) {
        scan.tracks.push_back(std::move(track));
    }
    return scan;
}

// One file that upsets the reader is one file without tags.
std::optional<application::FileMetadata> tagsOf(application::TrackMetadataProbe &probe, const std::string &path)
{
    try {
        return probe.read(path);
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::vector<std::string> wordsOf(const QString &search)
{
    std::vector<std::string> words;
    for (const QString &word : search.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        words.push_back(application::foldedText(word.toStdString()));
    }
    return words;
}

bool hasWord(const FolderTrack &track, const std::string &word)
{
    // The name too, also once there is a title: a row found by it stays.
    return track.foldedTitle.find(word) != std::string::npos || track.foldedArtist.find(word) != std::string::npos
        || track.foldedAlbum.find(word) != std::string::npos || track.foldedName.find(word) != std::string::npos;
}

QString countOf(std::size_t count, const char *one, const char *many)
{
    return QStringLiteral("%1 %2").arg(QString::number(count), QLatin1String(count == 1 ? one : many));
}

}  // namespace

FolderTrack folderTrackFor(const std::string &filePath)
{
    FolderTrack track;
    track.filePath = QString::fromStdString(filePath);
    track.fileName = track.filePath.section(QLatin1Char('/'), -1);
    track.foldedName = application::foldedText(track.fileName.toStdString());
    track.foldedTitle = track.foldedName;
    return track;
}

void takeTags(FolderTrack &track, const application::FileMetadata &tags)
{
    track.title = QString::fromStdString(tags.title).trimmed();
    track.artist = QString::fromStdString(tags.artist).trimmed();
    track.album = QString::fromStdString(tags.album).trimmed();
    track.durationSeconds = tags.durationSeconds;
    track.hasArtwork = tags.hasArtwork;
    track.foldedTitle = track.title.isEmpty() ? track.foldedName : application::foldedText(track.title.toStdString());
    track.foldedArtist = application::foldedText(track.artist.toStdString());
    track.foldedAlbum = application::foldedText(track.album.toStdString());
}

int FolderTrackListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : count();
}

QVariant FolderTrackListModel::data(const QModelIndex &index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid)) {
        return {};
    }
    const FolderTrack &track = m_tracks[static_cast<std::size_t>(m_order[static_cast<std::size_t>(index.row())])];
    switch (role) {
    case SourceIdRole:
    case FilePathRole:
        return track.filePath;
    case TitleRole:
        return track.title.isEmpty() ? track.fileName : track.title;
    case ArtistRole:
        return track.artist;
    case AlbumRole:
        return track.album;
    case DurationSecondsRole:
        return track.durationSeconds;
    case ArtworkPathRole:
        // The file itself: its cover is read out of it when it is drawn
        // (CoverCache). Asked for only where there is one.
        return track.hasArtwork ? toLocalFileUrl(track.filePath.toStdString()) : QString();
    case FallbackArtworkPathRole:
    case StreamingSourceRole:
        return QString();
    case CuesRole:
        return QVariantList();
    case UnreadableRole:
        return false;
    default:
        return {};
    }
}

QHash<int, QByteArray> FolderTrackListModel::roleNames() const
{
    // Made once: the player asks for them with every value of every row.
    static const QHash<int, QByteArray> names{
        {SourceIdRole, "sourceId"},
        {FilePathRole, "filePath"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {AlbumRole, "album"},
        {DurationSecondsRole, "durationSeconds"},
        {ArtworkPathRole, "artworkPath"},
        {FallbackArtworkPathRole, "fallbackArtworkPath"},
        {CuesRole, "cues"},
        {StreamingSourceRole, "streamingSource"},
        {UnreadableRole, "unreadable"},
    };
    return names;
}

int FolderTrackListModel::rowOf(const QString &filePath) const
{
    const auto at = m_trackOf.constFind(filePath);
    return at == m_trackOf.constEnd() ? -1 : m_rowOf[static_cast<std::size_t>(*at)];
}

std::unique_ptr<FolderTrackListModel> FolderTrackListModel::copyIn(const std::vector<int> &order) const
{
    std::vector<FolderTrack> tracks;
    tracks.reserve(order.size());
    for (const int track : order) {
        tracks.push_back(m_tracks[static_cast<std::size_t>(track)]);
    }
    auto copy = std::make_unique<FolderTrackListModel>();
    copy->setTracks(std::move(tracks), {});
    return copy;
}

std::unique_ptr<FolderTrackListModel> FolderTrackListModel::shownCopy() const
{
    return copyIn(m_order);
}

std::unique_ptr<FolderTrackListModel> FolderTrackListModel::wholeCopy(Arrangement arrangement) const
{
    arrangement.search.clear();
    return copyIn(orderFor(arrangement));
}

void FolderTrackListModel::setTracks(std::vector<FolderTrack> tracks, const Arrangement &arrangement)
{
    beginResetModel();
    m_tracks = std::move(tracks);
    m_trackOf.clear();
    m_trackOf.reserve(static_cast<qsizetype>(m_tracks.size()));
    for (std::size_t i = 0; i < m_tracks.size(); ++i) {
        m_trackOf.insert(m_tracks[i].filePath, static_cast<int>(i));
    }
    takeOrder(orderFor(arrangement));
    endResetModel();
    emit countChanged();
}

void FolderTrackListModel::fill(std::size_t first, std::vector<FolderTrack> tracks)
{
    std::vector<int> rows;
    for (std::size_t i = 0; i < tracks.size() && first + i < m_tracks.size(); ++i) {
        m_tracks[first + i] = std::move(tracks[i]);
        if (const int row = m_rowOf[first + i]; row >= 0) {
            rows.push_back(row);
        }
    }
    std::sort(rows.begin(), rows.end());
    static const QList<int> changed{TitleRole, ArtistRole, AlbumRole, DurationSecondsRole, ArtworkPathRole};
    for (std::size_t i = 0; i < rows.size();) {
        std::size_t end = i + 1;
        while (end < rows.size() && rows[end] == rows[end - 1] + 1) {
            ++end;
        }
        emit dataChanged(index(rows[i]), index(rows[end - 1]), changed);
        i = end;
    }
}

std::vector<int> FolderTrackListModel::orderFor(const Arrangement &arrangement) const
{
    const std::vector<std::string> words = wordsOf(arrangement.search);
    std::vector<int> order;
    order.reserve(m_tracks.size());
    for (std::size_t i = 0; i < m_tracks.size(); ++i) {
        const FolderTrack &track = m_tracks[i];
        if (std::all_of(words.begin(), words.end(), [&](const std::string &word) { return hasWord(track, word); })) {
            order.push_back(static_cast<int>(i));
        }
    }
    const auto sortBy = [&](auto less) {
        // Equal rows keep the order of their paths either way, so the
        // arguments change places rather than the answer.
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            const FolderTrack &left = m_tracks[static_cast<std::size_t>(arrangement.ascending ? a : b)];
            const FolderTrack &right = m_tracks[static_cast<std::size_t>(arrangement.ascending ? b : a)];
            return less(left, right);
        });
    };
    if (arrangement.sortField == QLatin1String("title")) {
        sortBy([](const FolderTrack &a, const FolderTrack &b) { return a.foldedTitle < b.foldedTitle; });
    } else if (arrangement.sortField == QLatin1String("artist")) {
        sortBy([](const FolderTrack &a, const FolderTrack &b) { return a.foldedArtist < b.foldedArtist; });
    } else if (arrangement.sortField == QLatin1String("album")) {
        sortBy([](const FolderTrack &a, const FolderTrack &b) { return a.foldedAlbum < b.foldedAlbum; });
    } else if (arrangement.sortField == QLatin1String("duration")) {
        sortBy([](const FolderTrack &a, const FolderTrack &b) { return a.durationSeconds < b.durationSeconds; });
    }
    return order;
}

void FolderTrackListModel::takeOrder(std::vector<int> order)
{
    m_order = std::move(order);
    m_rowOf.assign(m_tracks.size(), -1);
    for (std::size_t row = 0; row < m_order.size(); ++row) {
        m_rowOf[static_cast<std::size_t>(m_order[row])] = static_cast<int>(row);
    }
}

void FolderTrackListModel::arrange(const Arrangement &arrangement, Moves moves)
{
    std::vector<int> order = orderFor(arrangement);
    if (order == m_order) {
        return;
    }
    // The runs of new rows, if the rows there are keep their order.
    std::vector<std::pair<std::size_t, std::size_t>> runs;
    std::size_t kept = 0;
    for (std::size_t row = 0; row < order.size(); ++row) {
        if (kept < m_order.size() && order[row] == m_order[kept]) {
            ++kept;
        } else if (!runs.empty() && runs.back().second == row) {
            ++runs.back().second;
        } else {
            runs.emplace_back(row, row + 1);
        }
    }
    const bool onlyNew = kept == m_order.size();
    if (!onlyNew && moves == Moves::OnlyInsert) {
        return;  // rows would move: once the reading is over
    }
    if (onlyNew && runs.size() <= MostInsertedRuns) {
        for (const auto &[from, to] : runs) {
            beginInsertRows({}, static_cast<int>(from), static_cast<int>(to) - 1);
            std::vector<int> grown = m_order;
            grown.insert(grown.begin() + static_cast<std::ptrdiff_t>(from),
                         order.begin() + static_cast<std::ptrdiff_t>(from), order.begin() + static_cast<std::ptrdiff_t>(to));
            takeOrder(std::move(grown));
            endInsertRows();
        }
        emit countChanged();
        return;
    }
    if (order.size() == m_order.size() && !order.empty()) {
        // The same number of rows elsewhere: told as a sort, which leaves
        // the view where it is scrolled to.
        emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
        const QModelIndexList before = persistentIndexList();
        std::vector<int> tracks;
        for (const QModelIndex &index : before) {
            tracks.push_back(m_order[static_cast<std::size_t>(index.row())]);
        }
        takeOrder(std::move(order));
        QModelIndexList after;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            const int row = m_rowOf[static_cast<std::size_t>(tracks[i])];
            after << (row < 0 ? QModelIndex() : index(row, before[static_cast<qsizetype>(i)].column()));
        }
        changePersistentIndexList(before, after);
        emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
        return;
    }
    beginResetModel();
    takeOrder(std::move(order));
    endResetModel();
    emit countChanged();
}

FolderPlayerController::FolderPlayerController(QObject *parent)
    : QObject(parent), m_scanner(scanFolder),
      m_onlineOnly([](const std::string &path) { return infrastructure::isOnlineOnly(pathFromUtf8(path)); }),
      m_scan(this, [this] { emit progressChanged(); }),
      m_tags(this, [this] { emit progressChanged(); })
{
#ifdef SEABASS_HAVE_TAGLIB
    m_probe = std::make_shared<infrastructure::audio::TagLibMetadataProbe>();
#endif
}

FolderPlayerController::~FolderPlayerController() = default;

QString FolderPlayerController::folderName() const
{
    const QString name = m_folder.section(QLatin1Char('/'), -1, -1, QString::SectionSkipEmpty);
    return name.isEmpty() ? m_folder : name;
}

QStringList FolderPlayerController::notes() const
{
    QStringList notes;
    if (m_incomplete) {
        notes << QStringLiteral("Some of this folder could not be read, so its music may be missing here. "
                                "Check that you may open every folder in it, then open it again.");
    }
    if (m_linksLeftOut > 0) {
        notes << QStringLiteral("%1 to another place. "
                                "To play music from there, open that folder itself.")
                     .arg(countOf(m_linksLeftOut, "file or folder was left out: it is a link",
                                  "files or folders were left out: they are links"));
    }
    if (m_onlineOnlyFiles > 0) {
        notes << QStringLiteral("%1 only online, so the list shows the file name instead of the title. "
                                "Playing one downloads it. To see the titles, download the music to this computer, "
                                "then open the folder again.")
                     .arg(countOf(static_cast<std::size_t>(m_onlineOnlyFiles), "file is", "files are"));
    }
    if (m_stickGone) {
        // What could not be read says nothing about the files then.
        notes << QStringLiteral("The stick with this folder was removed, so its music cannot be played now. "
                                "Plug it in, then open the folder again.");
    } else if (m_unreadableFiles > 0) {
        notes << QStringLiteral("%1 could not be read and may not play. The list shows the file name instead.")
                     .arg(countOf(static_cast<std::size_t>(m_unreadableFiles), "file", "files"));
    }
    return notes;
}

void FolderPlayerController::setSearchText(const QString &text)
{
    if (m_arrangement.search == text) {
        return;
    }
    m_arrangement.search = text;
    emit searchTextChanged();
    m_tracks.arrange(m_arrangement, FolderTrackListModel::Moves::Allowed);
}

void FolderPlayerController::sortByColumn(const QString &field)
{
    if (m_arrangement.sortField != field) {
        m_arrangement.sortField = field;
        m_arrangement.ascending = true;
    } else if (m_arrangement.ascending) {
        m_arrangement.ascending = false;
    } else {
        m_arrangement.sortField.clear();
        m_arrangement.ascending = true;
    }
    emit sortChanged();
    m_tracks.arrange(m_arrangement, FolderTrackListModel::Moves::Allowed);
}

FolderTrackListModel *FolderPlayerController::listToGoOnWith(const QString &filePath) const
{
    if (m_tracks.rowOf(filePath) >= 0) {
        return m_tracks.shownCopy().release();
    }
    return m_tracks.holds(filePath) ? m_tracks.wholeCopy(m_arrangement).release() : nullptr;
}

void FolderPlayerController::openFolder(const QString &folderPath)
{
    if (folderPath.isEmpty()) {
        return;
    }
    stop();
    m_folder = folderPath;
    m_error.clear();
    m_tagsDone = 0;
    m_unreadableFiles = 0;
    m_onlineOnlyFiles = 0;
    m_stickGone = false;
    m_listed = false;
    m_incomplete = false;
    m_linksLeftOut = 0;
    m_tracks.setTracks({}, m_arrangement);
    emit folderChanged();
    const auto cannotOpen = [this] {
        m_error = QStringLiteral("This folder cannot be opened: %1. It may have been moved or deleted, its drive may not "
                                 "be connected, or you may not be allowed to read it. Check the folder, or choose another "
                                 "one.")
                      .arg(m_folder);
        emit progressChanged();
    };
    m_scan.restart(
        folderPath, folderPath,  // ends when the stick it is on goes, if it is on one
        [scanner = m_scanner, folder = folderPath.toStdString()](const application::CancellationToken &cancel) {
            return scanner(folder, cancel);
        },
        {[this, cannotOpen](Scan &&scan) {
             if (!scan.opened) {
                 cannotOpen();
                 return;
             }
             m_listed = true;
             m_incomplete = scan.incomplete;
             m_linksLeftOut = scan.linksLeftOut;
             m_tracks.setTracks(std::move(scan.tracks), m_arrangement);
             readTagsFrom(0);
             emit progressChanged();
         },
         [this, cannotOpen](const QString &message) {
             if (message != stickRemovedMessage()) {
                 cannotOpen();
                 return;
             }
             m_error = QStringLiteral("The stick with this folder was removed while Seabass looked for music. Plug it in, "
                                      "then open the folder again, or choose another one.");
             emit progressChanged();
         },
         {}});
}

void FolderPlayerController::stop()
{
    m_scan.cancel();
    m_tags.cancel();
}

void FolderPlayerController::readTagsFrom(std::size_t first)
{
    const std::vector<FolderTrack> &all = m_tracks.tracks();
    if (!m_probe || first >= all.size()) {
        return;
    }
    const std::size_t end = std::min(all.size(), first + TagBatchFiles);
    std::vector<FolderTrack> tracks(all.begin() + static_cast<std::ptrdiff_t>(first),
                                    all.begin() + static_cast<std::ptrdiff_t>(end));
    m_tags.restart(
        QString::number(first), m_folder,
        [probe = m_probe, onlineOnly = m_onlineOnly, tracks = std::move(tracks)](const application::CancellationToken &cancel) {
            const auto until = std::chrono::steady_clock::now() + TagBatchTime;
            TagBatch batch;
            for (const FolderTrack &file : tracks) {
                cancel.throwIfCancelled();
                FolderTrack track = file;
                const std::string path = track.filePath.toStdString();
                if (onlineOnly(path)) {
                    // Opening it would download it, and with it, one after
                    // the other, a whole collection.
                    ++batch.onlineOnly;
                } else if (const auto tags = tagsOf(*probe, path)) {
                    takeTags(track, *tags);
                } else {
                    ++batch.unreadable;
                }
                batch.tracks.push_back(std::move(track));
                if (std::chrono::steady_clock::now() >= until) {
                    break;
                }
            }
            return batch;
        },
        {[this, first](TagBatch &&batch) { tagsLanded(first, std::move(batch)); },
         // The stick went, or a thread cannot be had: the names stay.
         [this](const QString &message) {
             m_stickGone = message == stickRemovedMessage();
             emit progressChanged();
         },
         {}});
}

void FolderPlayerController::tagsLanded(std::size_t first, TagBatch batch)
{
    const std::size_t next = first + batch.tracks.size();
    m_unreadableFiles += batch.unreadable;
    m_onlineOnlyFiles += batch.onlineOnly;
    m_tagsDone = static_cast<int>(next);
    m_tracks.fill(first, std::move(batch.tracks));
    const bool last = next >= m_tracks.tracks().size();
    // Until the last, only a search can have new rows; by path and with no
    // search, the tags change nothing at all.
    if (!m_arrangement.search.isEmpty() || (last && !m_arrangement.sortField.isEmpty())) {
        m_tracks.arrange(m_arrangement,
                         last ? FolderTrackListModel::Moves::Allowed : FolderTrackListModel::Moves::OnlyInsert);
    }
    readTagsFrom(next);
    emit progressChanged();
}

}  // namespace seabass::gui
