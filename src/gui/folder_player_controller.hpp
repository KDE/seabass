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

#include <cstddef>
#include <functional>
#include <memory>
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

// The folder's files, by default in the order of their paths, with the
// roles the player's queue reads (PlaybackController::setQueue).
class FolderTrackListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(int count READ count NOTIFY countChanged)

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
        QString sortField;  // "title", "artist", "album", "duration"; empty: by path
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
    int trackCount() const { return static_cast<int>(m_tracks.size()); }
    const std::vector<FolderTrack> &tracks() const { return m_tracks; }
    int rowOf(const QString &filePath) const;
    bool holds(const QString &filePath) const { return m_trackOf.contains(filePath); }
    // The rows as they are shown now, or of all tracks as they would be
    // shown without the search, as a list of their own.
    std::unique_ptr<FolderTrackListModel> shownCopy() const;
    std::unique_ptr<FolderTrackListModel> wholeCopy(Arrangement arrangement) const;

    void setTracks(std::vector<FolderTrack> tracks, const Arrangement &arrangement);
    // `tracks` with their tags, in place of those from `first` on.
    void fill(std::size_t first, std::vector<FolderTrack> tracks);
    void arrange(const Arrangement &arrangement, Moves moves);

signals:
    void countChanged();

private:
    std::vector<int> orderFor(const Arrangement &arrangement) const;
    void takeOrder(std::vector<int> order);
    std::unique_ptr<FolderTrackListModel> copyIn(const std::vector<int> &order) const;

    std::vector<FolderTrack> m_tracks;  // by path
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
    // The files are being looked for.
    Q_PROPERTY(bool scanning READ scanning NOTIFY progressChanged)
    // They are listed, and their tags are being read.
    Q_PROPERTY(bool readingTags READ readingTags NOTIFY progressChanged)
    // They were looked for to the end: an empty list is an empty folder.
    Q_PROPERTY(bool listed READ listed NOTIFY progressChanged)
    Q_PROPERTY(int fileCount READ fileCount NOTIFY progressChanged)
    Q_PROPERTY(int tagsDone READ tagsDone NOTIFY progressChanged)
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
    bool scanning() const { return m_scan.busy(); }
    bool readingTags() const { return m_tags.busy(); }
    bool listed() const { return m_listed; }
    int fileCount() const { return m_tracks.trackCount(); }
    int tagsDone() const { return m_tagsDone; }
    QString errorMessage() const { return m_error; }
    QStringList notes() const;
    QString searchText() const { return m_arrangement.search; }
    void setSearchText(const QString &text);
    QString sortField() const { return m_arrangement.sortField; }
    bool sortAscending() const { return m_arrangement.ascending; }

    // Lists `folderPath` (a path, not a URL) in place of what was listed.
    Q_INVOKABLE void openFolder(const QString &folderPath);
    // Ends the reading; what is listed stays.
    Q_INVOKABLE void stop();
    // A click on a column: ascending, then descending, then by path again.
    Q_INVOKABLE void sortByColumn(const QString &field);
    // The row a file is on, -1 when it is not shown.
    Q_INVOKABLE int rowOf(const QString &filePath) const { return m_tracks.rowOf(filePath); }
    // A list for the player to go on with when this one hides `filePath` or
    // goes (PlaybackController::keepQueue): what is shown while the file is
    // in it, else every track in the order they are sorted in. Null for a
    // file that is not of this folder.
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
    void searchTextChanged();
    void sortChanged();

private:
    struct TagBatch
    {
        std::vector<FolderTrack> tracks;
        int unreadable = 0;
        int onlineOnly = 0;
    };

    void readTagsFrom(std::size_t first);
    void tagsLanded(std::size_t first, TagBatch batch);

    FolderTrackListModel m_tracks;
    FolderTrackListModel::Arrangement m_arrangement;
    QString m_folder;
    QString m_error;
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
    AsyncRequest<TagBatch> m_tags;
};

}  // namespace seabass::gui
