// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "folder_player_controller.hpp"

#include <QVariantList>

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "application/path_key.hpp"
#include "domain/playlist_file.hpp"
#include "gui/local_file_url.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/online_only.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/playlist_file_reader.hpp"
#include "infrastructure/stick_job_gate.hpp"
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

bool isPlayedHere(const std::string &path)
{
    if (infrastructure::cleanup::isAudioExtension(path)) {
        return true;
    }
    const std::string folded = application::foldedText(path);
    return std::any_of(playedHereToo().begin(), playedHereToo().end(),
                       [&](const std::string &extension) { return folded.ends_with(extension); });
}

// Tags land this many files at a time, or as many as a slow drive gives in
// this time, so a list fills in steadily on either.
constexpr std::size_t TagBatchFiles = 256;
constexpr std::chrono::milliseconds TagBatchTime{400};

// Rows that come in between go in one by one up to this many runs. The
// player looks its row up again after each, so beyond it the list is
// taken as new.
constexpr std::size_t MostInsertedRuns = 16;

// The files not found that are named; the rest are counted.
constexpr qsizetype MostNamed = 3;

std::string fileNameOf(const std::string &path)
{
    // Of a path as written on any system.
    return path.substr(path.find_last_of("/\\") + 1);
}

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
    for (const application::AudioFileOnDisk &file : walked.playlistFiles) {
        if (!fileNameOf(file.filePath).starts_with("._")) {
            scan.playlists.push_back(file.filePath);
        }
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

// A name out of a file, which may be long, or have lines of its own.
QString shortened(const QString &name)
{
    constexpr qsizetype Most = 80;
    const QString line = name.simplified();
    return line.size() <= Most ? line : line.left(Most - 3).trimmed() + QStringLiteral("...");
}

bool isOnServer(const std::string &path)
{
    return path.starts_with("//") || path.starts_with("\\\\");
}

std::string folderOf(const std::string &path)
{
    return path.substr(0, path.find_last_of("/\\"));
}

// A track of a playlist made on another computer, looked for where the
// playlist is now: "C:/Music/Set/a.mp3" as Music/Set/a.mp3, Set/a.mp3 or a.mp3
// in its folder. The longest end of the path that is there; empty: none is.
std::string foundWithPlaylist(const std::string &playlistFolder, const std::string &path,
                              const std::function<bool(const std::string &)> &exists)
{
    constexpr int MostNames = 8;
    std::string found;
    std::size_t cut = path.size();
    for (int names = 0; names < MostNames && cut != std::string::npos && cut > 0; ++names) {
        const std::size_t slash = path.rfind('/', cut - 1);  // path-ok: a file's path
        const std::size_t first = slash == std::string::npos ? 0 : slash + 1;
        const std::string name = path.substr(first, cut - first);
        if (name.empty() || name == ".." || name.back() == ':') {
            break;
        }
        const std::string here = playlistFolder + "/" + path.substr(first);
        if (exists(here)) {
            found = here;
        }
        cut = slash;
    }
    return found;
}

// Both normalized, with '/' between the names.
bool isBelow(const std::string &path, const std::string &folder)
{
    const std::string root = domain::lexicallyJoined(folder, "");
    return path.size() > root.size() && path.starts_with(root) && (root.ends_with('/') || path[root.size()] == '/');  // path-ok: files on disk
}

// Of the page's own: nobody picked the file here, as in the import.
QString refusalText(domain::RefusalReason reason)
{
    switch (reason) {
    case domain::RefusalReason::TooLarge:
        return QStringLiteral("This playlist is too large to be read here. Split it into smaller playlists in the program it "
                              "was made in.");
    case domain::RefusalReason::Stream:
        return QStringLiteral("This playlist is an internet stream. Only music files are played here.");
    case domain::RefusalReason::NoEntries:
        return QStringLiteral("This playlist is empty. Add tracks to it in the program it was made in, then choose it again.");
    case domain::RefusalReason::NotReadable:
        return QStringLiteral("This playlist could not be read. Check that it is still there, then choose it again.");
    case domain::RefusalReason::Damaged:
        break;
    }
    return QStringLiteral("This playlist file is damaged or of a kind Seabass cannot read. Export it again from the program it "
                          "was made in.");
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
    track.fileName = track.filePath.section(QLatin1Char('/'), -1);  // path-ok: a file's path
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
    copy->m_playlistPath = m_playlistPath;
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
    m_folderCount = m_tracks.size();
    m_playlist.reset();
    m_playlistPath.clear();
    m_trackOf.clear();
    m_trackOf.reserve(static_cast<qsizetype>(m_tracks.size()));
    for (std::size_t i = 0; i < m_tracks.size(); ++i) {
        m_trackOf.insert(m_tracks[i].filePath, static_cast<int>(i));
    }
    takeOrder(orderFor(arrangement));
    endResetModel();
    emit countChanged();
    emit playlistPathChanged();
}

void FolderTrackListModel::showPlaylist(const QString &playlistPath, const QStringList &filePaths,
                                        std::vector<FolderTrack> outside, const Arrangement &arrangement)
{
    // In no list yet, so no row changes for them.
    for (FolderTrack &track : outside) {
        if (!m_trackOf.contains(track.filePath)) {
            m_trackOf.insert(track.filePath, static_cast<int>(m_tracks.size()));
            m_tracks.push_back(std::move(track));
            m_rowOf.push_back(-1);
        }
    }
    std::vector<int> playlist;
    std::vector<bool> taken(m_tracks.size(), false);
    for (const QString &filePath : filePaths) {
        const auto at = m_trackOf.constFind(filePath);
        if (at != m_trackOf.constEnd() && !taken[static_cast<std::size_t>(*at)]) {
            taken[static_cast<std::size_t>(*at)] = true;
            playlist.push_back(*at);
        }
    }
    show(playlistPath, std::move(playlist), arrangement);
}

void FolderTrackListModel::showFolder(const Arrangement &arrangement)
{
    show({}, std::nullopt, arrangement);
}

bool FolderTrackListModel::lists(const QString &filePath) const
{
    const auto at = m_trackOf.constFind(filePath);
    return at != m_trackOf.constEnd()
        && (!m_playlist || std::find(m_playlist->begin(), m_playlist->end(), *at) != m_playlist->end());
}

void FolderTrackListModel::show(const QString &playlistPath, std::optional<std::vector<int>> playlist,
                                const Arrangement &arrangement)
{
    beginResetModel();
    m_playlistPath = playlistPath;
    m_playlist = std::move(playlist);
    takeOrder(orderFor(arrangement));
    endResetModel();
    emit countChanged();
    emit playlistPathChanged();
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
    const auto count = static_cast<std::size_t>(listCount());
    order.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const int at = m_playlist ? (*m_playlist)[i] : static_cast<int>(i);
        const FolderTrack &track = m_tracks[static_cast<std::size_t>(at)];
        if (std::all_of(words.begin(), words.end(), [&](const std::string &word) { return hasWord(track, word); })) {
            order.push_back(at);
        }
    }
    const auto sortBy = [&](auto less) {
        // Equal rows keep the order they have unsorted either way, so the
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
      m_drop(this, [this] { emit progressChanged(); }),
      m_tags(this, [this] { emit progressChanged(); }),
      m_playlist(this, [this] { emit progressChanged(); })
{
#ifdef SEABASS_HAVE_TAGLIB
    m_probe = std::make_shared<infrastructure::audio::TagLibMetadataProbe>();
#endif
}

FolderPlayerController::~FolderPlayerController() = default;

QString FolderPlayerController::folderName() const
{
    const QString name = m_folder.section(QLatin1Char('/'), -1, -1, QString::SectionSkipEmpty);  // path-ok: a folder's path
    return name.isEmpty() ? m_folder : name;
}

QString FolderPlayerController::dialogFolder() const
{
    return m_listed && !m_dropped && !isOnServer(m_folder.toStdString()) ? m_folder : QString();
}

QStringList FolderPlayerController::notes() const
{
    QStringList notes = leftOutNotes();
    if (!playlistPath().isEmpty()) {
        return m_stickGone ? notes << stickGoneNote() : notes;
    }
    if (m_droppedAddresses > 0) {
        notes << QStringLiteral("%1 left out: only files are played. "
                                "Copy the music to this computer, then drop it again.")
                     .arg(countOf(static_cast<std::size_t>(m_droppedAddresses), "web or network address was",
                                  "web or network addresses were"));
    }
    if (m_playlistsLeftOut > 0) {
        notes << QStringLiteral("%1 in a dropped folder. To see the playlists of a folder, drop that folder alone.")
                     .arg(countOf(m_playlistsLeftOut, "playlist is not shown: it is", "playlists are not shown: they are"));
    }
    if (m_incomplete) {
        notes << (m_dropped ? QStringLiteral("Some of what was dropped could not be read, so its music may be missing here. "
                                             "Check that you may open every folder in it, then drop it again.")
                            : QStringLiteral("Some of this folder could not be read, so its music may be missing here. "
                                             "Check that you may open every folder in it, then open it again."));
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
                                "then %2 again.")
                     .arg(countOf(static_cast<std::size_t>(m_onlineOnlyFiles), "file is", "files are"),
                          m_dropped ? QStringLiteral("drop it") : QStringLiteral("open the folder"));
    }
    if (m_stickGone) {
        // What could not be read says nothing about the files then.
        notes << stickGoneNote();
    } else if (m_unreadableFiles > 0) {
        notes << QStringLiteral("%1 could not be read and may not play. The list shows the file name instead.")
                     .arg(countOf(static_cast<std::size_t>(m_unreadableFiles), "file", "files"));
    }
    return notes;
}

QString FolderPlayerController::stickGoneNote() const
{
    return m_dropped ? QStringLiteral("A stick with music in this list was removed, so that music cannot be played now. "
                                      "Plug it in, then drop the music again.")
                     : QStringLiteral("The stick with this folder was removed, so its music cannot be played now. "
                                      "Plug it in, then open the folder again.");
}

// What a playlist, or a drop, names and the list does not have.
QStringList FolderPlayerController::leftOutNotes() const
{
    const PlaylistRead &read = m_playlistRead;
    QStringList notes;
    if (read.missingCount > 0) {
        QString names;
        if (!read.missing.isEmpty()) {
            const std::size_t more = read.missingCount - static_cast<std::size_t>(read.missing.size());
            names = QStringLiteral(": ") + read.missing.join(QStringLiteral(", "))
                + (more > 0 ? QStringLiteral(" and %1 more").arg(more) : QString());
        }
        notes << QStringLiteral("%1 not found%2. %3 been moved, renamed or deleted.")
                     .arg(m_dropped ? countOf(read.missingCount, "track was", "tracks were")
                                    : countOf(read.missingCount, "track of this playlist was", "tracks of this playlist were"),
                          names,
                          read.missingCount == 1 ? QStringLiteral("It may have") : QStringLiteral("They may have"));
    }
    if (read.onServers > 0) {
        notes << QStringLiteral("%1 on a network server and left out. To play music from there, open that folder itself.")
                     .arg(countOf(read.onServers, "track is", "tracks are"));
    }
    if (read.streams > 0) {
        notes << QStringLiteral("%1 left out: only files are played here.")
                     .arg(countOf(read.streams, "internet stream was", "internet streams were"));
    }
    if (read.notMusic > 0) {
        notes << QStringLiteral("%1 left out: not a music file.").arg(m_dropped ? countOf(read.notMusic, "file was", "files were")
                                                                               : countOf(read.notMusic, "entry was", "entries were"));
    }
    if (read.again > 0) {
        notes << QStringLiteral("%1 in this playlist more than once and listed once.")
                     .arg(countOf(read.again, "track is", "tracks are"));
    }
    if (read.byName > 0) {
        // Another file of that name would play as well.
        notes << QStringLiteral("%1 in the playlist's folder.")
                     .arg(countOf(read.byName, "track was found by its file name", "tracks were found by their file names"));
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
    return m_tracks.lists(filePath) ? m_tracks.wholeCopy(m_arrangement).release() : nullptr;
}

void FolderPlayerController::begin(const QString &folderPath, bool dropped)
{
    stop();
    m_folder = folderPath;
    m_dropped = dropped;
    m_scopes = {folderPath};
    m_droppedAddresses = 0;
    m_playlistsLeftOut = 0;
    m_error.clear();
    m_tagsDone = 0;
    m_unreadableFiles = 0;
    m_onlineOnlyFiles = 0;
    m_stickGone = false;
    m_listed = false;
    m_incomplete = false;
    m_linksLeftOut = 0;
    takePlaylists({});
    m_playlistError.clear();
    m_playlistRead = {};
    m_tracks.setTracks({}, m_arrangement);
    emit folderChanged();
}

void FolderPlayerController::openDropped(const QStringList &paths, int addresses)
{
    if (paths.isEmpty()) {
        return;
    }
    // In the order they were dropped, whatever the last list was sorted by.
    m_arrangement.sortField.clear();
    m_arrangement.ascending = true;
    begin({}, true);
    m_scopes = paths;
    m_droppedAddresses = addresses;
    emit sortChanged();
    std::vector<std::string> files;
    files.reserve(static_cast<std::size_t>(paths.size()));
    for (const QString &path : paths) {
        files.push_back(path.toStdString());
    }
    m_drop.restartOnSticks(
        paths.first(), m_scopes,
        [scanner = m_scanner, files = std::move(files), alone = addresses == 0](const application::CancellationToken &cancel) {
            return readDrop(files, alone, scanner, cancel);
        },
        {[this](Drop &&drop) {
             if (!drop.folder.isEmpty()) {
                 emit droppedFolder(drop.folder);
                 return;
             }
             if (drop.tracks.empty()) {
                 m_error = !drop.left.refusal.isEmpty()
                     ? drop.left.refusal
                     : QStringLiteral("There is no music to play in what was dropped. Drop audio files, a playlist file, or "
                                      "a folder with music.");
                 emit progressChanged();
                 return;
             }
             m_listed = true;
             m_incomplete = drop.incomplete;
             m_linksLeftOut = drop.linksLeftOut;
             m_playlistsLeftOut = drop.playlistsLeftOut;
             m_playlistRead = std::move(drop.left);
             m_tracks.setTracks(std::move(drop.tracks), m_arrangement);
             readTagsFrom(0);
             emit progressChanged();
             emit droppedListed();
         },
         [this](const QString &message) {
             m_error = message == stickRemovedMessage()
                 ? QStringLiteral("A stick with this music was removed while Seabass looked at it. Plug it in, then drop "
                                  "the music again.")
                 : QStringLiteral("What was dropped could not be read. Check that it is still there, then drop it again.");
             emit progressChanged();
         },
         {}});
    emit progressChanged();
}

void FolderPlayerController::openFolder(const QString &folderPath)
{
    if (folderPath.isEmpty()) {
        return;
    }
    begin(folderPath, false);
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
             takePlaylists(scan.playlists);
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
    m_drop.cancel();
    m_tags.cancel();
    m_playlist.cancel();
}

void FolderPlayerController::takePlaylists(const std::vector<std::string> &paths)
{
    struct Found
    {
        std::string key;
        QString path;
        QString name;
    };
    std::vector<Found> found;
    std::map<std::string, int> named;
    for (const std::string &path : paths) {
        const std::string file = fileNameOf(path);
        const std::string name = file.substr(0, file.find_last_of('.'));
        found.push_back({application::foldedText(name), QString::fromStdString(path), QString::fromStdString(name)});
        ++named[found.back().key];
    }
    std::sort(found.begin(), found.end(),
              [](const Found &a, const Found &b) { return a.key != b.key ? a.key < b.key : a.path < b.path; });
    const QString root = m_folder.endsWith(QLatin1Char('/')) ? m_folder : m_folder + QLatin1Char('/');
    m_playlists.clear();
    for (const Found &playlist : found) {
        const bool twin = named[playlist.key] > 1;
        const QString inFolder = playlist.path.startsWith(root) ? playlist.path.mid(root.size()) : playlist.path;
        m_playlists << QVariantMap{{QStringLiteral("path"), playlist.path},
                                   {QStringLiteral("name"), playlist.name},
                                   {QStringLiteral("detail"), twin ? inFolder : QString()}};
    }
    emit playlistsChanged();
}

FolderPlayerController::PlaylistRead FolderPlayerController::readPlaylist(const std::string &playlistPath,
                                                                          const std::string &folder,
                                                                          std::vector<std::string> folderFiles,
                                                                          const application::CancellationToken &cancel)
{
    using domain::EntryMatch;
    PlaylistRead read;
    const domain::ParsedPlaylist parsed = infrastructure::readPlaylistFile(playlistPath);
    if (!parsed.refusal.empty()) {
        read.refusal = refusalText(parsed.refusalReason);
        return read;
    }
    const std::vector<std::string> roots = folder.empty() ? std::vector<std::string>{} : std::vector<std::string>{folder};
    domain::ResolveFacts facts = infrastructure::diskResolveFacts(std::move(folderFiles), roots,
                                                                  application::normalizedPathKey);
    // No link followed to see whether it ends in the folder: that asks the
    // disk about every file in it, minutes on a slow one. A track named by
    // way of a link plays all the same, as one from elsewhere.
    facts.canonical = {};
    // Every track outside the folder is a question to a disk, which may be slow.
    facts.exists = [exists = std::move(facts.exists), &cancel](const std::string &path) {
        cancel.throwIfCancelled();
        return exists(path);
    };
    std::set<std::string> taken;
    std::map<std::string, std::vector<std::string>> known;  // by the key that ignores capitals
    const std::set<std::string> inFolder(facts.candidates.begin(), facts.candidates.end());
    for (const std::string &file : facts.candidates) {
        known[facts.pathKey(file)].push_back(file);
    }
    // "A.MP3" is the listed "a.mp3" where the disk makes no difference
    // between capitals, and a file of its own where it does: the disk says.
    const auto asListed = [&](const std::string &file) {
        std::vector<std::string> &same = known[facts.pathKey(file)];
        if (std::find(same.begin(), same.end(), file) != same.end()) {
            return file;
        }
        for (const std::string &one : same) {
            std::error_code ec;
            if (std::filesystem::equivalent(infrastructure::longPathSafe(pathFromUtf8(one)), infrastructure::longPathSafe(pathFromUtf8(file)), ec)) {
                return one;
            }
        }
        same.push_back(file);
        return file;
    };
    // False: not listed for it.
    const auto take = [&](const std::string &named) {
        if (!isPlayedHere(named)) {
            ++read.notMusic;
            return false;
        }
        const std::string file = asListed(named);
        if (!taken.insert(file).second) {
            ++read.again;
            return false;
        }
        read.filePaths << QString::fromStdString(file);
        if (!inFolder.contains(file)) {
            read.outside.push_back(folderTrackFor(file));
        }
        return true;
    };
    read.missingCount = parsed.entriesWithoutFile;
    for (const domain::ResolvedEntry &entry : domain::resolvePlaylist(playlistPath, parsed, facts).entries) {
        switch (entry.match) {
        case EntryMatch::Exact:
        case EntryMatch::Folded:
        case EntryMatch::ViaLink:
        case EntryMatch::Rebased:
            take(entry.sourceFile);
            break;
        case EntryMatch::Unsure:
            // Files whose names differ in capitals or accents only: for
            // listening, the first is as good as none.
            read.filePaths << QString::fromStdString(entry.unsureOf.front());
            break;
        case EntryMatch::Outside:
            take(entry.sourceFile);
            break;
        case EntryMatch::Duplicate:
            ++read.again;
            break;
        case EntryMatch::Stream:
            ++read.streams;
            break;
        case EntryMatch::NestedPlaylist:
            ++read.notMusic;
            break;
        case EntryMatch::Missing: {
            const domain::Location location = domain::classifyLocation(entry.entry.location);
            if (const std::string here = foundWithPlaylist(folderOf(playlistPath), location.path, facts.exists); !here.empty()) {
                read.byName += take(here) ? 1 : 0;
                break;
            }
            // On a server a name like "../other/a.mp3" leads to the server
            // too, and was never asked about.
            const bool leadsToServer = location.kind == domain::LocationKind::Relative && isOnServer(playlistPath)
                && (folder.empty() || !isBelow(domain::lexicallyJoined(folderOf(playlistPath), location.path), folder));
            if (location.kind == domain::LocationKind::Unc || leadsToServer) {
                ++read.onServers;
                break;
            }
            ++read.missingCount;
            const std::string name =
                entry.entry.displayTitle.empty() ? fileNameOf(location.path) : entry.entry.displayTitle;
            if (!name.empty() && read.missing.size() < MostNamed) {
                read.missing << shortened(QString::fromStdString(name));
            }
            break;
        }
        }
    }
    return read;
}

FolderPlayerController::Drop FolderPlayerController::readDrop(const std::vector<std::string> &paths, bool alone, const Scanner &scanner,
                                                              const application::CancellationToken &cancel)
{
    namespace fs = std::filesystem;
    Drop drop;
    std::set<std::string> listed;
    const auto list = [&](FolderTrack track) {
        if (listed.insert(track.filePath.toStdString()).second) {
            drop.tracks.push_back(std::move(track));
        }
    };
    for (const std::string &path : paths) {
        cancel.throwIfCancelled();
        std::error_code ec;
        const fs::file_status status = fs::status(infrastructure::longPathSafe(pathFromUtf8(path)), ec);
        if (fs::is_directory(status)) {
            if (alone && paths.size() == 1) {
                drop.folder = QString::fromStdString(path);
                return drop;
            }
            Scan scan = scanner(path, cancel);
            drop.incomplete = drop.incomplete || !scan.opened || scan.incomplete;
            drop.linksLeftOut += scan.linksLeftOut;
            drop.playlistsLeftOut += scan.playlists.size();
            for (FolderTrack &track : scan.tracks) {
                list(std::move(track));
            }
        } else if (!fs::exists(status)) {
            ++drop.left.missingCount;
            if (drop.left.missing.size() < MostNamed) {
                drop.left.missing << QString::fromStdString(fileNameOf(path));
            }
        } else if (!fs::is_regular_file(status)) {
            ++drop.left.notMusic;  // a pipe or a device: reading one may never end
        } else if (domain::isPlaylistFileExtension(path)) {
            PlaylistRead read = readPlaylist(path, {}, {}, cancel);
            if (!read.refusal.isEmpty()) {
                drop.left.refusal = read.refusal;
                ++drop.left.notMusic;
            }
            for (FolderTrack &track : read.outside) {
                list(std::move(track));
            }
            for (const QString &name : read.missing) {
                if (drop.left.missing.size() < MostNamed) {
                    drop.left.missing << name;
                }
            }
            drop.left.missingCount += read.missingCount;
            drop.left.onServers += read.onServers;
            drop.left.byName += read.byName;
            drop.left.streams += read.streams;
            drop.left.notMusic += read.notMusic;
        } else if (isPlayedHere(path)) {
            list(folderTrackFor(path));
        } else {
            ++drop.left.notMusic;
        }
    }
    return drop;
}

void FolderPlayerController::choosePlaylist(const QString &playlistPath)
{
    if (playlistPath.isEmpty() && this->playlistPath().isEmpty()) {
        return;
    }
    m_playlist.cancel();
    m_playlistError.clear();
    m_playlistRead = {};
    m_arrangement.sortField.clear();
    m_arrangement.ascending = true;
    // Empty until it is read, so that no other list goes by its name. The
    // sort is told of after: it is the new list's, not the last one's.
    if (playlistPath.isEmpty()) {
        m_tracks.showFolder(m_arrangement);
    } else {
        m_tracks.showPlaylist(playlistPath, {}, {}, m_arrangement);
    }
    emit sortChanged();
    if (playlistPath.isEmpty()) {
        emit progressChanged();
        return;
    }
    std::vector<std::string> folderFiles;
    folderFiles.reserve(static_cast<std::size_t>(m_tracks.folderCount()));
    for (int i = 0; i < m_tracks.folderCount(); ++i) {
        folderFiles.push_back(m_tracks.tracks()[static_cast<std::size_t>(i)].filePath.toStdString());
    }
    m_playlist.restart(
        playlistPath, m_folder,
        [path = playlistPath.toStdString(), folder = m_folder.toStdString(),
         files = std::move(folderFiles)](const application::CancellationToken &cancel) {
            return readPlaylist(path, folder, files, cancel);
        },
        {[this, playlistPath](PlaylistRead &&read) {
             m_tracks.showPlaylist(playlistPath, read.filePaths, std::move(read.outside), m_arrangement);
             m_playlistError = read.refusal;
             m_playlistRead = std::move(read);
             if (m_playlistError.isEmpty() && m_tracks.listCount() == 0) {
                 m_playlistError = QStringLiteral("None of the tracks in this playlist can be played here.");
             }
             // Those outside the folder have no tags yet.
             if (!m_tags.busy() && !m_stickGone) {
                 readTagsFrom(static_cast<std::size_t>(m_tagsDone));
             }
             emit progressChanged();
         },
         [this](const QString &message) {
             m_stickGone = m_stickGone || message == stickRemovedMessage();
             m_playlistError = m_stickGone ? QStringLiteral("This playlist was not read: its stick was removed.")
                                           : QStringLiteral("This playlist could not be read. Check that it is still there, "
                                                            "then choose it again.");
             emit progressChanged();
         },
         {}});
    emit progressChanged();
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
    m_tags.restartOnSticks(
        QString::number(first), m_scopes,
        [probe = m_probe, onlineOnly = m_onlineOnly, tracks = std::move(tracks), first,
         inFolder = static_cast<std::size_t>(m_tracks.folderCount())](const application::CancellationToken &cancel) {
            const auto until = std::chrono::steady_clock::now() + TagBatchTime;
            TagBatch batch;
            for (const FolderTrack &file : tracks) {
                cancel.throwIfCancelled();
                FolderTrack track = file;
                const std::string path = track.filePath.toStdString();
                // The notes that count these are the folder's.
                const int counted = first + batch.tracks.size() < inFolder ? 1 : 0;
                if (infrastructure::StickJobGate::instance().readsRefused(pathFromUtf8(path))) {
                    // On a stick that is being restored: its name stays. The
                    // folder's own stick ends all of this when it goes.
                } else if (onlineOnly(path)) {
                    // Opening it would download it, and with it, one after
                    // the other, a whole collection.
                    batch.onlineOnly += counted;
                } else if (const auto tags = tagsOf(*probe, path)) {
                    takeTags(track, *tags);
                } else {
                    batch.unreadable += counted;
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
    // Until the last, only a search can have new rows; unsorted and with no
    // search, the tags change nothing at all.
    if (!m_arrangement.search.isEmpty() || (last && !m_arrangement.sortField.isEmpty())) {
        m_tracks.arrange(m_arrangement,
                         last ? FolderTrackListModel::Moves::Allowed : FolderTrackListModel::Moves::OnlyInsert);
    }
    readTagsFrom(next);
    emit progressChanged();
}

}  // namespace seabass::gui
