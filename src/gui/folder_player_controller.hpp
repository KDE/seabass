// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantList>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "gui/async_request.hpp"

namespace seabass::gui
{

// One audio file of the folder. The folded texts are what search and sort
// compare, made once, off the GUI thread.
struct FolderTrack
{
    QString filePath;
    QString fileName;
    QString title;  // empty: none in the file, and the name stands in
    QString artist;
    QString album;
    double durationSeconds = 0.0;  // 0: not known (yet)
    bool hasArtwork = false;       // a cover inside the file
    std::string foldedTitle;       // of the title shown
    std::string foldedArtist;
    std::string foldedAlbum;
    std::string foldedName;
};
FolderTrack folderTrackFor(const std::string &filePath);
void takeTags(FolderTrack &track, const application::FileMetadata &tags);

// The folder's files, by default in the order of their paths, or those of
// one playlist, in its order, with the roles the player's queue reads
// (PlaybackController::setQueue). A playlist may name files outside the
// folder: they are held here too, and are shown in no other list.
class FolderTrackListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    // The playlist file these are the tracks of; empty: all of the folder.
    Q_PROPERTY(QString playlistPath READ playlistPath NOTIFY playlistPathChanged)

public:
    enum Role {
        SourceIdRole = Qt::UserRole + 1,  // the path: a folder has no other id
        FilePathRole,
        TitleRole,
        ArtistRole,
        AlbumRole,
        DurationSecondsRole,
        ArtworkPathRole,
        FallbackArtworkPathRole,
        CuesRole,
        StreamingSourceRole,
        UnreadableRole,
    };

    struct Arrangement
    {
        QString search;
        QString sortField;  // "title", "artist", "album", "duration"; empty: by path, or as in the playlist
        bool ascending = true;
    };
    enum class Moves
    {
        Allowed,
        // Only rows that come in between: the rows in sight stay in their
        // order while tags are still being read.
        OnlyInsert,
    };

    using QAbstractListModel::QAbstractListModel;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return static_cast<int>(m_order.size()); }
    // The tracks inside the folder.
    int folderCount() const { return static_cast<int>(m_folderCount); }
    // Those of the list chosen, all of the folder or a playlist, searched or not.
    int listCount() const { return m_playlist ? static_cast<int>(m_playlist->size()) : folderCount(); }
    QString playlistPath() const { return m_playlistPath; }
    // The folder's, by path, and then those that only a playlist named.
    const std::vector<FolderTrack> &tracks() const { return m_tracks; }
    int rowOf(const QString &filePath) const;
    // Whether it is in the list chosen, shown or not.
    bool lists(const QString &filePath) const;
    // The rows as they are shown now, or of all tracks as they would be
    // shown without the search, as a list of their own.
    std::unique_ptr<FolderTrackListModel> shownCopy() const;
    std::unique_ptr<FolderTrackListModel> wholeCopy(Arrangement arrangement) const;

    void setTracks(std::vector<FolderTrack> tracks, const Arrangement &arrangement);
    // Shows the tracks of a playlist file, in this order, each once.
    // `outside` are those of them that may not be known yet.
    void showPlaylist(const QString &playlistPath, const QStringList &filePaths, std::vector<FolderTrack> outside,
                      const Arrangement &arrangement);
    void showFolder(const Arrangement &arrangement);
    // `tracks` with their tags, in place of those from `first` on.
    void fill(std::size_t first, std::vector<FolderTrack> tracks);
    void arrange(const Arrangement &arrangement, Moves moves);

signals:
    void countChanged();
    void playlistPathChanged();

private:
    std::vector<int> orderFor(const Arrangement &arrangement) const;
    void takeOrder(std::vector<int> order);
    std::unique_ptr<FolderTrackListModel> copyIn(const std::vector<int> &order) const;

    void show(const QString &playlistPath, std::optional<std::vector<int>> playlist, const Arrangement &arrangement);

    std::vector<FolderTrack> m_tracks;  // by path, then those outside the folder
    std::size_t m_folderCount = 0;
    std::optional<std::vector<int>> m_playlist;  // its tracks, in its order
    QString m_playlistPath;
    std::vector<int> m_order;           // the track of each row
    std::vector<int> m_rowOf;           // the row of each track, -1: not shown
    QHash<QString, int> m_trackOf;      // by path
};

// Play Music From a Folder (#458): lists the audio files of one folder of
// this computer and reads their tags, for the player. Read only, without
// exception: nothing in the folder is written, moved or made, so neither
// MetadataCache nor DurationCache (they keep a file in the folder they
// read) nor anything else of a library is used here. The tags stay in
// memory.
class FolderPlayerController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::FolderTrackListModel *tracks READ tracks CONSTANT)
    Q_PROPERTY(QString folderPath READ folderPath NOTIFY folderChanged)
    Q_PROPERTY(QString folderName READ folderName NOTIFY folderChanged)
    // Files dropped on the window are listed (or looked for) in place of a
    // folder, in the order they were dropped; folderPath is empty then.
    Q_PROPERTY(bool dropped READ dropped NOTIFY folderChanged)
    Q_PROPERTY(QString dialogFolder READ dialogFolder NOTIFY progressChanged)
    // The files are being looked for.
    Q_PROPERTY(bool scanning READ scanning NOTIFY progressChanged)
    // They are listed, and their tags are being read.
    Q_PROPERTY(bool readingTags READ readingTags NOTIFY progressChanged)
    // They were looked for to the end: an empty list is an empty folder.
    Q_PROPERTY(bool listed READ listed NOTIFY progressChanged)
    Q_PROPERTY(int fileCount READ fileCount NOTIFY progressChanged)
    // The tracks of the list chosen, searched or not.
    Q_PROPERTY(int listCount READ listCount NOTIFY progressChanged)
    Q_PROPERTY(int tagsDone READ tagsDone NOTIFY progressChanged)
    Q_PROPERTY(int tagsWanted READ tagsWanted NOTIFY progressChanged)
    // The playlist files of the folder, by name: {path, name, detail}, the
    // detail telling apart those of one name.
    Q_PROPERTY(QVariantList playlists READ playlists NOTIFY playlistsChanged)
    // The one chosen, empty for all of the folder. Its tracks are listed
    // once it is read.
    Q_PROPERTY(QString playlistPath READ playlistPath NOTIFY progressChanged)
    Q_PROPERTY(bool readingPlaylist READ readingPlaylist NOTIFY progressChanged)
    // Why the playlist chosen shows no track; empty when it does.
    Q_PROPERTY(QString playlistError READ playlistError NOTIFY progressChanged)
    // Why there is no list; empty when there is one.
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY progressChanged)
    // What the list leaves out or could not read, a sentence or two each.
    Q_PROPERTY(QStringList notes READ notes NOTIFY progressChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchTextChanged)
    Q_PROPERTY(QString sortField READ sortField NOTIFY sortChanged)
    Q_PROPERTY(bool sortAscending READ sortAscending NOTIFY sortChanged)

public:
    // What the search for files found.
    struct Scan
    {
        std::vector<FolderTrack> tracks;
        std::vector<std::string> playlists;  // their paths
        bool opened = false;
        bool incomplete = false;
        std::size_t linksLeftOut = 0;
    };
    using Scanner = std::function<Scan(const std::string &folder, const application::CancellationToken &cancel)>;

    explicit FolderPlayerController(QObject *parent = nullptr);
    ~FolderPlayerController() override;

    FolderTrackListModel *tracks() { return &m_tracks; }
    QString folderPath() const { return m_folder; }
    QString folderName() const;
    bool dropped() const { return m_dropped; }
    // Where a dialog for another folder starts; empty: where it likes. The
    // system reads that folder in the window's own thread, so it is one that
    // answered, and none that a server has.
    QString dialogFolder() const;
    bool scanning() const { return m_scan.busy() || m_drop.busy(); }
    bool readingTags() const { return m_tags.busy(); }
    bool listed() const { return m_listed; }
    int fileCount() const { return m_tracks.folderCount(); }
    int listCount() const { return m_tracks.listCount(); }
    int tagsDone() const { return m_tagsDone; }
    int tagsWanted() const { return static_cast<int>(m_tracks.tracks().size()); }
    QVariantList playlists() const { return m_playlists; }
    QString playlistPath() const { return m_tracks.playlistPath(); }
    bool readingPlaylist() const { return m_playlist.busy(); }
    QString playlistError() const { return m_playlistError; }
    QString errorMessage() const { return m_error; }
    QStringList notes() const;
    QString searchText() const { return m_arrangement.search; }
    void setSearchText(const QString &text);
    QString sortField() const { return m_arrangement.sortField; }
    bool sortAscending() const { return m_arrangement.ascending; }

    // Lists `folderPath` (a path, not a URL) in place of what was listed.
    Q_INVOKABLE void openFolder(const QString &folderPath);
    // Lists dropped files (paths, not URLs), what is in dropped folders and
    // the tracks of dropped playlist files, then tells droppedListed(). One
    // folder alone is only told: droppedFolder().
    // `addresses`: how many web or network addresses came with them, which
    // are only counted.
    Q_INVOKABLE void openDropped(const QStringList &paths, int addresses = 0);
    // Lists the tracks of one of `playlists`, in its order, read anew each
    // time; empty: all of the folder again. Either way without a sort, which
    // would hide the playlist's own order.
    Q_INVOKABLE void choosePlaylist(const QString &playlistPath);
    // Ends the reading; what is listed stays.
    Q_INVOKABLE void stop();
    // A click on a column: ascending, then descending, then unsorted again.
    Q_INVOKABLE void sortByColumn(const QString &field);
    // The row a file is on, -1 when it is not shown.
    Q_INVOKABLE int rowOf(const QString &filePath) const { return m_tracks.rowOf(filePath); }
    // A list for the player to go on with when this one hides `filePath` or
    // goes (PlaybackController::keepQueue): what is shown while the file is
    // in it, else the whole list chosen in the order it is sorted in. Null
    // for a file that is not of that list.
    // js-owner: the caller's; the player it is given to becomes its parent,
    // and an object with a parent is never collected.
    Q_INVOKABLE seabass::gui::FolderTrackListModel *listToGoOnWith(const QString &filePath) const;

    void setScannerForTesting(Scanner scanner) { m_scanner = std::move(scanner); }
    void setOnlineOnlyForTesting(std::function<bool(const std::string &filePath)> onlineOnly)
    {
        m_onlineOnly = std::move(onlineOnly);
    }
    void setProbeForTesting(std::shared_ptr<application::TrackMetadataProbe> probe) { m_probe = std::move(probe); }

signals:
    void folderChanged();
    void progressChanged();
    void playlistsChanged();
    void droppedFolder(const QString &folderPath);
    void droppedListed();
    void searchTextChanged();
    void sortChanged();

private:
    struct TagBatch
    {
        std::vector<FolderTrack> tracks;
        int unreadable = 0;
        int onlineOnly = 0;
    };

    // What a playlist file came to.
    struct PlaylistRead
    {
        QString refusal;
        QStringList filePaths;             // to play, in its order
        std::vector<FolderTrack> outside;  // those of them not in the folder
        QStringList missing;               // the names of the first few
        std::size_t missingCount = 0;
        std::size_t onServers = 0;
        std::size_t streams = 0;
        std::size_t notMusic = 0;
        std::size_t again = 0;
        std::size_t byName = 0;  // not where the playlist says, but with it
    };
    // What a drop came to: one folder, or tracks.
    struct Drop
    {
        QString folder;
        std::vector<FolderTrack> tracks;
        PlaylistRead left;  // what of it is not listed; its lists are not used
        bool incomplete = false;
        std::size_t linksLeftOut = 0;
        std::size_t playlistsLeftOut = 0;  // in the folders among it
    };
    // `alone`: nothing else was dropped with them.
    static Drop readDrop(const std::vector<std::string> &paths, bool alone, const Scanner &scanner,
                         const application::CancellationToken &cancel);
    void begin(const QString &folderPath, bool dropped);
    QString stickGoneNote() const;
    QStringList leftOutNotes() const;
    // `folder` empty: a playlist of no folder.
    static PlaylistRead readPlaylist(const std::string &playlistPath, const std::string &folder,
                                     std::vector<std::string> folderFiles, const application::CancellationToken &cancel);
    void takePlaylists(const std::vector<std::string> &paths);
    void readTagsFrom(std::size_t first);
    void tagsLanded(std::size_t first, TagBatch batch);

    FolderTrackListModel m_tracks;
    FolderTrackListModel::Arrangement m_arrangement;
    QString m_folder;
    bool m_dropped = false;
    // Where the files are, for the sticks they may be on: reading them ends
    // when one of those goes.
    QStringList m_scopes;
    int m_droppedAddresses = 0;
    std::size_t m_playlistsLeftOut = 0;
    QString m_error;
    QVariantList m_playlists;
    QString m_playlistError;
    PlaylistRead m_playlistRead;  // its counts, for the notes
    int m_tagsDone = 0;
    int m_unreadableFiles = 0;
    int m_onlineOnlyFiles = 0;
    bool m_stickGone = false;  // while its tags were being read
    bool m_listed = false;
    bool m_incomplete = false;
    std::size_t m_linksLeftOut = 0;
    Scanner m_scanner;
    // On a worker thread, before a file is opened for its tags.
    std::function<bool(const std::string &filePath)> m_onlineOnly;
    // Shared with the worker, which may outlive this object. Null in a
    // build that cannot read tags.
    std::shared_ptr<application::TrackMetadataProbe> m_probe;
    // Last, so that they end first.
    AsyncRequest<Scan> m_scan;
    AsyncRequest<Drop> m_drop;
    AsyncRequest<TagBatch> m_tags;
    AsyncRequest<PlaylistRead> m_playlist;
};

}  // namespace seabass::gui
