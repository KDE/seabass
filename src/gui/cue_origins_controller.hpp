// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <memory>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/cue_origins.hpp"
#include "domain/track.hpp"
#include "gui/async_request.hpp"

namespace seabass::gui
{

class LibraryEditSession;
class QtProgressReporter;

// One catalog row whose file has a cue origins record (#192): the row as
// read, its cues on its library's own timeline (Engine's for an Engine
// row, whose cues as read are gridShiftMs later), and where each line of
// its library stands against them (domain::cueOriginStandings()).
struct CueOriginsRow
{
    QString path;  // the catalog folder the row is written under
    domain::Track track;
    double gridShiftMs = 0.0;
    std::string library;  // cueOriginsLibraryOf()
    std::vector<domain::CuePoint> now;
    std::vector<domain::CueOriginLineState> states;
};

// One audio file's record and the rows of it that have lines.
struct CueOriginsTrack
{
    std::string key;
    domain::CueOrigins record;
    std::vector<CueOriginsRow> rows;
    // Its lines whose cue is away from where the DJ set it, and those
    // whose cue the DJ moved since.
    int away() const;
    int movedSince() const;
};

struct CueOriginsScan
{
    std::vector<CueOriginsTrack> tracks;
    // Records that could not be read (damaged, or an I/O error): not
    // listed, said.
    int unreadableRecords = 0;
};

// The scan, off the GUI thread: every library present read at the catalog
// cache's cue stage, each row's record looked up. With `onlyFilePath`, the
// one audio file's record only, and nothing read when it has none. A stick
// with no record at all reads no catalog. Free, so a test can run it on a
// stick copy without a controller.
std::shared_ptr<const CueOriginsScan> scanCueOrigins(const QString &rekordboxPath, const QString &enginePath,
                                                     const QString &onlyFilePath,
                                                     application::ProgressReporter &progress,
                                                     application::CancellationToken cancel);

// The tracks listed: one a record, its lines as QML reads them.
class CueOriginsListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Roles {
        KeyRole = Qt::UserRole + 1,
        TitleRole,
        ArtistRole,
        ArtworkPathRole,
        // The row the cover plays: its format, catalog, id, file, cues.
        FormatRole,
        LibraryPathRole,
        SourceIdRole,
        FilePathRole,
        CuesRole,
        // One map a line: {id, library, cue, colour, name, firstMs, nowMs,
        // offMs, history, standing ("away", "movedSince"), selected, sure,
        // alsoName, alsoNameOn, alsoColour, alsoColourOn, colourNow,
        // colourFirst}. Colour and name as putting it back leaves them.
        // alsoName and alsoColour are the words of a box of their own,
        // empty for none: the cue's name or colour may be the DJ's own,
        // and stays unless asked for (setLineLook()). Not sure: nothing
        // but those to put back.
        LinesRole,
        AwayCountRole,
        SelectedCountRole,
        // Of the away lines, the sure ones, and of them the chosen.
        SureCountRole,
        SureSelectedCountRole,
        StagedRole,
    };
    struct Entry
    {
        std::size_t track = 0;  // into the scan's tracks
        QVariantList lines;
        int away = 0;
        int selected = 0;
        int sure = 0;
        int sureSelected = 0;
        bool staged = false;
    };

    explicit CueOriginsListModel(QObject *parent = nullptr);
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const { return static_cast<int>(m_entries.size()); }
    Q_INVOKABLE QVariantMap get(int row) const;

    void reset(const std::shared_ptr<const CueOriginsScan> &scan, std::vector<Entry> entries);
    void update(int row, Entry entry);
    const std::vector<Entry> &entries() const { return m_entries; }
    const CueOriginsTrack &trackOf(const Entry &entry) const { return m_scan->tracks[entry.track]; }

signals:
    void countChanged();

private:
    std::shared_ptr<const CueOriginsScan> m_scan;
    std::vector<Entry> m_entries;
};

// "Cue points Seabass moved" (#192): the tracks with a cue point that a
// path of Seabass's moved and that is still where Seabass left it, each
// cue with where the DJ first put it. Chosen cues are staged as
// PutBackCuesChange, one a catalog row; nothing is written before the
// page's Save. A cue the DJ moved on a player since is listed dimmed and
// cannot be chosen: that place is the DJ's.
class CueOriginsController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(seabass::gui::CueOriginsListModel *tracks READ tracks CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY writingChanged)
    Q_PROPERTY(bool checked READ checked NOTIFY scanChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString scanLabel READ scanLabel NOTIFY scanProgressChanged)
    // One audio file only (the track's details), its moved-since lines
    // listed too; empty for the whole stick. Set before scan().
    Q_PROPERTY(QString onlyFilePath READ onlyFilePath WRITE setOnlyFilePath NOTIFY scanChanged)
    // The playlist the list is narrowed to, "" for every track.
    Q_PROPERTY(QString playlistName READ playlistName WRITE setPlaylistName NOTIFY listChanged)
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY scanChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY scanChanged)
    // Over the whole scan, whatever the playlist: tracks with a cue point
    // that can go back, for Library Health's card; records not readable.
    Q_PROPERTY(int awayTrackCount READ awayTrackCount NOTIFY scanChanged)
    Q_PROPERTY(int unreadableRecords READ unreadableRecords NOTIFY scanChanged)
    // Of the tracks listed.
    Q_PROPERTY(int awayCount READ awayCount NOTIFY listChanged)
    Q_PROPERTY(int movedSinceCount READ movedSinceCount NOTIFY listChanged)
    // Lines Select All would still choose.
    Q_PROPERTY(int selectableCount READ selectableCount NOTIFY listChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY listChanged)
    Q_PROPERTY(int selectedTrackCount READ selectedTrackCount NOTIFY listChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY listChanged)

public:
    explicit CueOriginsController(QObject *parent = nullptr);
    ~CueOriginsController() override;

    CueOriginsListModel *tracks() { return &m_model; }
    bool busy() const { return m_scan.busy(); }
    bool writing() const;
    bool checked() const { return m_result != nullptr; }
    QString errorMessage() const { return m_errorMessage; }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString scanLabel() const { return m_scanLabel; }
    QString onlyFilePath() const { return m_onlyFilePath; }
    void setOnlyFilePath(const QString &path);
    QString playlistName() const { return m_playlistName; }
    void setPlaylistName(const QString &name);
    QStringList playlistNames() const { return m_playlistNames; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    int awayTrackCount() const;
    int unreadableRecords() const { return m_result ? m_result->unreadableRecords : 0; }
    int awayCount() const;
    int movedSinceCount() const;
    int selectableCount() const;
    int selectedCount() const { return static_cast<int>(m_selected.size()); }
    int selectedTrackCount() const;
    int stagedCount() const { return static_cast<int>(m_staged.size()); }

    // rekordboxPath is the stick's PIONEER folder and enginePath its
    // Engine Library folder; either may be empty.
    Q_INVOKABLE void scan(const QString &rekordboxPath, const QString &enginePath);
    Q_INVOKABLE void cancelScan();
    // A line by its id (the lines role's), every line of a track that can
    // go back, or every one listed; those not sure only by setLineLook().
    Q_INVOKABLE void setLineSelected(int row, const QString &lineId, bool selected);
    // Puts the line's first name (`what` "name") or colour ("colour") back
    // too, and chooses the line; off, they stay as they are.
    Q_INVOKABLE void setLineLook(int row, const QString &lineId, const QString &what, bool on);
    Q_INVOKABLE void setTrackSelected(int row, bool selected);
    Q_INVOKABLE void selectAll(bool selected);
    // Stages the chosen cues, one change a catalog row; takes back what
    // this page staged.
    Q_INVOKABLE void stage();
    Q_INVOKABLE void unstage();
    // The stick's PIONEER and Engine Library folders beside a catalog
    // folder, those that are there: {rekordboxPath, enginePath}. For a
    // page opened from one row of one library.
    Q_INVOKABLE static QVariantMap catalogPathsBeside(const QString &libraryPath);

signals:
    void busyChanged();
    void writingChanged();
    void scanChanged();
    void listChanged();
    void errorMessageChanged();
    void scanProgressChanged();

private:
    void attachSession();
    void setErrorMessage(const QString &message);
    std::shared_ptr<QtProgressReporter> makeReporter();
    void setScanProgress(int current, int total, const QString &label);
    void relist();
    CueOriginsListModel::Entry entryFor(std::size_t track) const;
    bool listed(const CueOriginsTrack &track) const;

    QString m_rekordboxPath;
    QString m_enginePath;
    QString m_onlyFilePath;
    QString m_playlistName;
    QStringList m_playlistNames;
    QVariantMap m_playlistTrackCounts;
    QString m_errorMessage;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_scanLabel;
    std::shared_ptr<const CueOriginsScan> m_result;
    CueOriginsListModel m_model;
    void deselect(const QString &lineId);
    void clearSelection();
    QSet<QString> m_selected;          // line ids
    QSet<QString> m_alsoName;          // of those, setLineLook()'s
    QSet<QString> m_alsoColour;
    QSet<QString> m_staged;            // track keys
    QStringList m_stagedChangeIds;
    QPointer<LibraryEditSession> m_session;
    bool m_rescanAfterSave = false;
    AsyncRequest<std::shared_ptr<const CueOriginsScan>> m_scan{this, [this] { emit busyChanged(); }};
};

}  // namespace seabass::gui
