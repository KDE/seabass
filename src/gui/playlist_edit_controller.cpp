// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "playlist_edit_controller.hpp"
#include "gui/product_names.hpp"

#include <QCursor>
#include <QDateTime>
#include <QGuiApplication>
#include <QSettings>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <memory>
#include <set>
#include <vector>

#include "application/path_key.hpp"
#include "application/playlist_name_rule.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/tracks_to_delete.hpp"
#include "domain/playlist_choice.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/track_delete_plan.hpp"
#include "gui/future_result.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/stick_catalogs.hpp"
#include "seabass_version.hpp"

namespace seabass::gui
{

namespace
{

std::vector<std::string> toStdTitles(const QStringList &titles)
{
    std::vector<std::string> out;
    for (const QString &title : titles) {
        out.push_back(title.toStdString());
    }
    return out;
}

// Between the entries of a folder's contents (folderEntries()) where a
// staged delete-folder is kept over a crash, and between the playlists a
// deleteTrack was agreed with: none holds it.
constexpr QChar FolderEntriesSeparator = u'\x1e';

QString displayNames(const QStringList &libraries)
{
    QStringList names;
    for (const QString &l : libraries) {
        names << (l == QLatin1String("onelibrary") ? QStringLiteral("OneLibrary")
                  : l == QLatin1String("engine")   ? productName(domain::product_names::kEngineDj)
                                                   : productName(domain::product_names::kRekordbox));
    }
    return names.join(QStringLiteral(", "));
}

// Why an add is refused where one of `libraries` has no other row for the
// file than one that may mean another (#479); empty when none has.
QString rowNotToldRefusal(const PlaylistWhereabouts::FileRows &rows, const QStringList &libraries,
                          const QString &title, const QString &playlist)
{
    std::set<std::string> formats;
    for (const QString &library : libraries) {
        if (rows.fileNotTold.contains(library)) {
            formats.insert(library.toStdString());
        }
    }
    return formats.empty() ? QString()
                           : QStringLiteral("\"%1\" is not added to \"%2\": %3. %4")
                                 .arg(title, playlist, rowNotToldWhy(formats),
                                      rowNotToldAdvice(QStringLiteral("add the track again")));
}

// "rekordbox", "rekordbox and Engine", "rekordbox, OneLibrary and Engine".
QString spokenNames(const QStringList &libraries)
{
    QStringList names;
    for (const QString &l : libraries) {
        names << displayNames({l});
    }
    if (names.size() <= 1) {
        return names.join(QString());
    }
    const QString last = names.takeLast();
    return names.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last;
}

// The path on the stick of the playlist Browse lists as `listed`.
QString pathListedAs(const QString &listed, const QStringList &titles)
{
    return QString::fromStdString(domain::playlistPathListedAs(listed.toStdString(), toStdTitles(titles)));
}

// What a lookup by path found, with the libraries where several playlists
// have the path narrowed to the one of these titles (#324): it is there,
// or others are (titles that are not its own), or it is there twice.
void narrowToTitles(PlaylistWhereabouts &where, const PlaylistTitlesWhereabouts &titled,
                    const std::vector<std::string> &titles)
{
    for (const QString &library : QStringList(where.several)) {
        if (titled.several.contains(library)) {
            continue;
        }
        where.several.removeAll(library);
        where.toldApart << library;
        where.folders.removeAll(library);
        where.holdingOthers.removeAll(library);
        where.titles[library] = titled.having.contains(library) ? titles : std::vector<std::string>{};
        if (titled.folders.contains(library)) {
            where.folders << library;
        }
        if (titled.holdingOthers.contains(library)) {
            where.holdingOthers << library;
        }
    }
    for (const QString &library : titled.unreadable) {
        if (!where.unreadable.contains(library)) {
            where.unreadable << library;
        }
    }
}

// A folder's new order refused at staging (#384): in the libraries on
// the stick named here, two playlists at that level share a title, and
// the order, keyed on titles, could not say which is which. Empty when
// none does.
QString levelTwiceRefusal(const PlaylistWhereabouts &where, const QStringList &folderTitles)
{
    // Grouped by title, in the order of the libraries on the stick: one
    // title in most cases, another per library where they differ.
    std::vector<std::pair<std::string, QStringList>> byTitle;
    for (const QString &library : where.onStick) {
        const auto twice = where.levelTwice.find(library);
        if (twice == where.levelTwice.end()) {
            continue;
        }
        auto at = std::find_if(byTitle.begin(), byTitle.end(),
                               [&](const auto &group) { return group.first == twice->second; });
        if (at == byTitle.end()) {
            byTitle.push_back({twice->second, {}});
            at = byTitle.end() - 1;
        }
        at->second << library;
    }
    if (byTitle.empty()) {
        return {};
    }
    const QString place = folderTitles.isEmpty()
                              ? QStringLiteral("at the top level")
                              : QStringLiteral("in \"%1\"").arg(folderTitles.join(QLatin1Char('/')));
    if (byTitle.size() == 1) {
        const QString in = spokenNames(byTitle.front().second);
        return QStringLiteral("Not moved: two playlists %1 are both called \"%2\" in %3, so Seabass cannot tell "
                              "them apart to write the new order. Rename one of them in %3, then drag again.")
            .arg(place, QString::fromStdString(byTitle.front().first), in);
    }
    QStringList pairs;
    QStringList libraries;
    for (const auto &[title, in] : byTitle) {
        pairs << QStringLiteral("\"%1\" in %2").arg(QString::fromStdString(title), spokenNames(in));
        libraries += in;
    }
    const QString last = pairs.takeLast();
    return QStringLiteral("Not moved: %1, two playlists share a name: %2 and %3, so Seabass cannot tell them apart "
                          "to write the new order. Rename one of each pair in %4, then drag again.")
        .arg(place, pairs.join(QStringLiteral(", ")), last, spokenNames(libraries));
}

// Save refuses it as well (smartlistsRefusal), and with it everything else
// that waits; empty when Engine's is not among `libraries` or has none.
QString smartlistsRefusalFor(const QString &playlist, const QString &done, const QStringList &libraries,
                             const PlaylistWhereabouts &where)
{
    if (where.smartlists == 0 || !libraries.contains(QStringLiteral("engine"))) {
        return {};
    }
    return QStringLiteral("\"%1\" is not %2: %3.").arg(playlist, done, QString::fromStdString(smartlistsRefusal(where.smartlists)));
}

// A rename that gives a folder and Engine's playlist one name (#420): the
// ids it goes by may be reused, so the person hears what it does.
QString joinedWords(const QString &from, const QString &to)
{
    return QStringLiteral("\"%1\" and \"%2\" are one playlist to Seabass once you Save. If they are two playlists, "
                          "take the rename back.")
        .arg(from, to);
}

QString ambiguous(const QString &playlist, const QStringList &libraries)
{
    return QStringLiteral("More than one playlist is called \"%1\" (in %2), so Seabass cannot tell which "
                          "one you mean. Rename one of them in rekordbox or Engine DJ first.")
        .arg(playlist, displayNames(libraries));
}

// What a delete of a playlist reaches, by Browse's rule (569bf941): the
// libraries holding it as a playlist. One where the node at that path is
// a folder (rekordbox, OneLibrary) is not this playlist, and one where it
// holds other playlists (Engine) would take them along: both are left
// alone, `why` says so, and a delete with its tracks takes no track on
// their word (planPlaylistTracksDeletion's leftAlone).
// So is one where another playlist only reads the same (#324).
struct DeleteReach : PlaylistReach
{
    QString why;
};
DeleteReach deleteReach(const PlaylistWhereabouts &where, const std::optional<domain::PlaylistPath> &wanted)
{
    DeleteReach reach{playlistReach(where, wanted), {}};
    QStringList why;
    if (!reach.folders.isEmpty()) {
        why << QStringLiteral("In %1 it is a folder, not a playlist, and it stays with everything in it.")
                   .arg(spokenNames(reach.folders));
    }
    if (!reach.holding.isEmpty()) {
        why << QStringLiteral("In %1 it holds other playlists, and it stays with them. To delete it there, "
                              "delete or move those and Save first.")
                   .arg(spokenNames(reach.holding));
    }
    if (!reach.others.isEmpty()) {
        why << QStringLiteral("In %1 it is another playlist, with other folders and another name that only read the "
                              "same, and it stays.")
                   .arg(spokenNames(reach.others));
    }
    reach.why = why.join(QLatin1Char(' '));
    return reach;
}

// A delete without titles would take whatever the path finds at Save (#324).
QString titlesUnknown(const QString &playlist)
{
    return QStringLiteral("\"%1\" is not deleted: Seabass could not read which folders it lies in, so it cannot tell "
                          "it from another playlist that reads the same. Open Browse Library again, then delete it "
                          "from its row.")
        .arg(playlist);
}

// Why nothing of `playlist` is deleted, or "".
QString deleteRefusal(const QString &playlist, const DeleteReach &reach)
{
    if (!reach.undecided.isEmpty()) {
        return QStringLiteral("\"%1\" is not deleted: %2 have different playlists that read the same, and Seabass "
                              "cannot tell which one you mean. Open Browse Library again, then delete it from its "
                              "row.")
            .arg(playlist, spokenNames(reach.undecided));
    }
    return reach.libraries.isEmpty() ? QStringLiteral("\"%1\" is not deleted. %2").arg(playlist, reach.why) : QString();
}

// Why no track of `playlist` is edited, or "".
QString trackEditRefusal(const QString &playlist, const PlaylistReach &reach)
{
    return reach.undecided.isEmpty()
               ? QString()
               : QStringLiteral("\"%1\" is not changed: %2 have different playlists that read the same, and Seabass "
                                "cannot tell which one you mean. Rename one of them and Save, then try again.")
                     .arg(playlist, spokenNames(reach.undecided));
}

// The same for an edit of its tracks whose playlist's titles could not be
// read (#324), or "": without a "/" the path can be no other playlist.
QString trackEditUnknown(const QString &playlist, const OnlyPlaylist &only)
{
    if (only.path || !playlist.contains(QLatin1Char('/'))) {
        return {};
    }
    return QStringLiteral("\"%1\" is not changed: Seabass could not read which folders it lies in, so it cannot tell it "
                          "from another playlist that reads the same. Open Browse Library again, then try again.")
        .arg(playlist);
}

QString movesStayText(const QString &playlist, std::size_t moves)
{
    return moves == 1 ? QStringLiteral("What was to move to \"%1\" stays where it is.").arg(playlist)
                      : QStringLiteral("%1 tracks that were to move to \"%2\" stay where they are.").arg(moves).arg(playlist);
}

// The tracks of `playlist` in every library on the stick, and what
// deleting them comes to. From the catalogs as Browse has them (the cache
// LibraryCatalogCache keeps, at its tracks-and-playlists stage), so a
// library Browse is showing is not read again. Runs off the GUI thread.
std::shared_ptr<const PlaylistTracksRead> readPlaylistTracks(const QString &rekordboxPath, const QString &enginePath,
                                                             const std::string &playlist, const QStringList &leftAlone)
{
    auto read = std::make_shared<PlaylistTracksRead>();
    try {
        const std::string libraryPath = (rekordboxPath.isEmpty() ? enginePath : rekordboxPath).toStdString();
        StickCatalogRead stick = readAllStickCatalogTracks(libraryPath, application::CancellationToken::none());
        for (const std::string &failed : stick.failed) {
            read->unreadable << QString::fromStdString(failed);
        }
        read->enginePlaylistsUnread = stick.enginePlaylistsUnread;
        std::vector<domain::PlaylistCatalog> catalogs;
        if (stick.catalogs.rekordbox) {
            catalogs.push_back({"rekordbox", std::move(*stick.catalogs.rekordbox)});
        }
        if (stick.catalogs.oneLibrary) {
            catalogs.push_back({"onelibrary", std::move(*stick.catalogs.oneLibrary)});
        }
        if (stick.catalogs.engine) {
            catalogs.push_back({"engine", std::move(*stick.catalogs.engine)});
        }
        std::vector<std::string> alone;
        for (const QString &library : leftAlone) {
            alone.push_back(library.toStdString());
        }
        read->plan = application::playlistTracksDeletion(catalogs, playlist, alone);
    } catch (const std::exception &e) {
        read->error = userFacingReadError(QString::fromUtf8(e.what()));
    }
    return read;
}

// What the question before a delete says where the songs in Engine's playlists
// did not read (#647), or "": `consequence` and `also` as in
// enginePlaylistsUnreadMessage().
QString engineUnreadText(const std::string &why, const QString &consequence, const QString &also)
{
    return why.empty() ? QString() : enginePlaylistsUnreadMessage(why, consequence, QStringLiteral("this stick's"), also);
}
QString engineUnreadForTracks(const std::string &why)
{
    return engineUnreadText(why, QStringLiteral("playlists of Engine DJ's are not named here"),
                            QStringLiteral("It is safer to cancel."));
}

// The files a plan lets go, as DeleteTracksChange takes them: each with
// its rows and, for every library the stick has (`onStick`) that had no
// row for the file when the plan was read, one naming the file there all
// the same. The change looks a file up at Save in the libraries its rows
// name, so this is what makes it ask every library on the stick, as each
// is by then: one that has gained a row for the file since, in a
// playlist, keeps the file.
std::vector<DeleteTracksChange::Entry> entriesOf(const domain::PlaylistTracksDeletion &plan, const QStringList &onStick)
{
    std::vector<DeleteTracksChange::Entry> entries;
    for (const auto &track : plan.going) {
        DeleteTracksChange::Entry entry{track.filePath, track.title, track.artist, track.rows, {}, track.otherFiles};
        for (const QString &library : onStick) {
            const std::string format = library.toStdString();
            const bool has = std::any_of(entry.rows.begin(), entry.rows.end(),
                                         [&](const domain::Track &row) { return row.format == format; });
            if (!has) {
                domain::Track row;
                row.format = format;
                row.filePath = track.filePath;
                row.title = track.title;
                row.artist = track.artist;
                entry.rows.push_back(std::move(row));
                entry.standIns.push_back(format);
            }
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

// The files a playlist's delete takes with it, relative to the stick, which
// may be mounted elsewhere when a kept edit is staged again.
QStringList filesGoing(const domain::PlaylistTracksDeletion &plan, const QString &mountPoint)
{
    QStringList files;
    for (const auto &track : plan.going) {
        files << StagedEditsStore::relativeTo(mountPoint, QString::fromStdString(track.filePath));
    }
    return files;
}

// Why a playlist's tracks may not go although the user agreed to `agreed`:
// one of them is not in it. Empty when all are.
QString notAgreedTo(const QString &playlist, const domain::PlaylistTracksDeletion &plan, const QString &mountPoint,
                    const QStringList &agreed)
{
    std::set<std::string> keys;
    for (const QString &file : agreed) {
        keys.insert(application::normalizedPathKey(file.toStdString()));
    }
    const QStringList files = filesGoing(plan, mountPoint);
    QStringList names;
    for (qsizetype i = 0; i < files.size(); ++i) {
        if (!keys.count(application::normalizedPathKey(files[i].toStdString()))) {
            const QString title = QString::fromStdString(plan.going[static_cast<std::size_t>(i)].title);
            const QString file = files[i].section(QLatin1Char('/'), -1);  // path-ok: a file's path, for its name
            names << QStringLiteral("\"%1\"").arg(title.isEmpty() ? file : title);
        }
    }
    if (names.isEmpty()) {
        return {};
    }
    constexpr qsizetype Named = 3;
    if (names.size() > Named) {
        const qsizetype more = names.size() - Named;
        names = names.mid(0, Named);
        names << QStringLiteral("%1 more").arg(more);
    }
    const QString last = names.takeLast();
    return QStringLiteral("\"%1\" would take %2 with it now, which you did not agree to: the stick has changed since. "
                          "Nothing is staged. Choose Delete playlist and its tracks again to see what would go.")
        .arg(playlist, names.isEmpty() ? last : names.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last);
}

// PlaylistEditController::lastAddPlaylist, in the settings: Browse makes
// a controller per page, and the playlist being put together is the same
// one after a restart.
constexpr const char *LastAddKey = "lastAddPlaylist";

// What cannot be in a name, why, and what next.
QString semicolonRefusal(const QString &what)
{
    return QStringLiteral("%1: %2 uses that character to tell a name from its folder. Choose another name.")
        .arg(what, productName(domain::product_names::kEngineDj));
}
QString slashOrSemicolonRefusal(const QString &what)
{
    return QStringLiteral("%1: Seabass finds it by its path, where \"/\" parts the names, and %2 uses \";\" for that. "
                          "Choose another name.")
        .arg(what, productName(domain::product_names::kEngineDj));
}

// A playlist name as a create or a rename takes it: trimmed; empty when
// it is none, `why` saying so. A "/" in it is part of the one title
// (#324); Engine parts titles with a ";", so that is never taken.
QString playlistName(const QString &name, QString &why)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
        why = QStringLiteral("A playlist needs a name.");
        return {};
    }
    if (trimmed.contains(QLatin1Char(';'))) {
        why = semicolonRefusal(QStringLiteral("A playlist name cannot hold \";\""));
        return {};
    }
    return trimmed;
}

// The same for a name that takes no "/" either: a folder's, and that of a
// playlist made only where it is missing, which is looked for by its path.
QString nameWithoutSlash(const QString &name, const QString &refusal, QString &why)
{
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char(';'))) {
        why = refusal;
        return {};
    }
    return playlistName(name, why);
}

}  // namespace

PlaylistEditController::PlaylistEditController(QObject *parent) : QObject(parent)
{
    connect(&m_lookupWatcher, &QFutureWatcher<std::pair<PlaylistWhereabouts, PlaylistWhereabouts>>::finished, this,
            &PlaylistEditController::onLookupFinished);
    connect(this, &PlaylistEditController::pendingChanged, this, &PlaylistEditController::writeSnapshot);
}

PlaylistEditController::~PlaylistEditController()
{
    // What is queued is dropped; the one running finishes on its own and
    // is never heard of. The cursor goes back either way.
    m_lookups.clear();
    if (m_busy) {
        QGuiApplication::restoreOverrideCursor();
    }
}

bool PlaylistEditController::attachSession(const QString &rekordboxPath, const QString &enginePath)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session =
        registry->sessionFor(registry->libraryIdForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        // An ask waiting for the page was about the other stick.
        if (asksWaiting() > 0) {
            m_waitingAdds.clear();
            m_waitingBatches.clear();
            emit waitingAdditionsDropped();
        }
        m_session = session;
        m_madeAsFolder.clear();
        // Whatever the page took at the other stick's save is not this one's.
        emit saveWroteNothing();
        if (m_session) {
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                // Whoever staged them: the id alone says what goes.
                if (changeId == QLatin1String("undo:last-save")) {
                    m_madeAsFolder.clear();
                }
                if (const QString deletePrefix = DeletePlaylistChange::idFor(std::string());
                    changeId.startsWith(deletePrefix)) {
                    moveMade(changeId.mid(deletePrefix.size()), QString());
                }
                if (const QString folderDeletePrefix = DeleteFolderChange::idFor(std::string());
                    changeId.startsWith(folderDeletePrefix)) {
                    moveMade(changeId.mid(folderDeletePrefix.size()), QString());
                }
                if (m_staged.erase(changeId) > 0) {
                    if (const QString folderPrefix = CreateFolderChange::idFor(std::string());
                        changeId.startsWith(folderPrefix)) {
                        m_madeAsFolder[changeId.mid(folderPrefix.size())] = true;
                    }
                    if (const QString playlistPrefix = CreatePlaylistChange::idFor(std::string());
                        changeId.startsWith(playlistPrefix)) {
                        m_madeAsFolder[changeId.mid(playlistPrefix.size())] = false;
                    }
                    if (changeId.startsWith(RenamePlaylistChange::idFor(std::string()))
                        || changeId.startsWith(RenameFolderChange::idFor(std::string()))) {
                        for (const Rename &r : m_renames) {
                            if (r.id == changeId) {
                                moveMade(r.path, r.to);
                            }
                        }
                    }
                    if (const auto it = m_requests.find(changeId);
                        changeId.startsWith(MovePlaylistChange::idFor({})) && it != m_requests.end()) {
                        const QString from = it->second.playlist.split(PlaylistFileSeparator).join(QLatin1Char('/'));
                        QStringList to = it->second.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
                        to << it->second.playlist.section(PlaylistFileSeparator, -1);
                        moveMade(from, to.join(QLatin1Char('/')));
                    }
                    noteApplied(changeId);
                    forgetUnstagedNewPlaylists();
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
            });
            connect(m_session, &LibraryEditSession::pendingChanged, this, [this]() {
                // An import stages or takes back its creates in the session
                // alone (#547): tell the page when the names it makes change.
                const QStringList now = importMadePlaylists();
                if (now != m_importMade) {
                    m_importMade = now;
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
            });
            m_importMade = importMadePlaylists();
            connect(m_session, &LibraryEditSession::aboutToSave, this, &PlaylistEditController::aboutToSave);
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
                // A delete of a playlist's tracks whose playlist's delete
                // is no longer staged (it was written, and the save was
                // then cancelled or stopped) is dropped: left staged, the
                // next save would take the tracks with nothing on the
                // page to say so or to take it back. They stay on the
                // stick, in no playlist.
                {
                    const QString tracksPrefix = DeleteTracksChange::idForPlaylist(std::string());
                    std::vector<QString> orphaned;
                    for (const QString &id : m_staged) {
                        if (id.startsWith(tracksPrefix)
                            && m_staged.count(DeletePlaylistChange::idFor(id.mid(tracksPrefix.size()).toStdString())) == 0) {
                            orphaned.push_back(id);
                        }
                    }
                    for (const QString &id : orphaned) {
                        unstage(id);
                    }
                }
                // Nor does a removal wait whose add had its turn, and was
                // left alone, before the save was cancelled.
                {
                    std::vector<std::pair<QString, StagedEditRequest>> alone;
                    for (const auto &[id, request] : m_requests) {
                        if (!request.moveTo.isEmpty() && m_staged.count(id) > 0
                            && m_staged.count(AddToPlaylistChange::idFor(request.moveTo.toStdString(),
                                                                         request.file.toStdString())) == 0) {
                            alone.emplace_back(id, request);
                        }
                    }
                    for (const auto &[id, request] : alone) {
                        unstage(id);
                    }
                    if (alone.size() == 1) {
                        emit movesTakenBack(QStringLiteral("\"%1\" stays in \"%2\": the save was cancelled before it was taken out. "
                                              "Move it again if it should go.")
                                   .arg(alone.front().second.title, alone.front().second.playlist));
                    } else if (!alone.empty()) {
                        emit movesTakenBack(QStringLiteral("%1 tracks stay in their playlists: the save was cancelled before they "
                                              "were taken out. Move them again if they should go.")
                                   .arg(alone.size()));
                    }
                }
                // Worded first: the page shows it when it hears of the save.
                const QString described = describeApplied();
                m_appliedKinds.clear();
                m_appliedPlaylists.clear();
                m_appliedRenames.clear();
                m_appliedMovedTo.clear();
                m_appliedMoveNodes.clear();
                m_appliedWhere.clear();
                m_appliedAlreadyIn.clear();
                m_appliedReordered.clear();
                m_appliedTrackDeletes.clear();
                if (m_lastSavedSummary != described) {
                    m_lastSavedSummary = described;
                    emit lastSavedSummaryChanged();
                }
                if (summary.value("written").toInt() > 0) {
                    emit playlistsSaved();
                } else {
                    emit saveWroteNothing();
                }
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                // Discarded with everything else: an ask still out would
                // stage an add (and its create) into the emptied session.
                if (asksWaiting() > 0) {
                    m_waitingAdds.clear();
                    m_waitingBatches.clear();
                    emit waitingAdditionsDropped();
                }
                if (!m_staged.empty()) {
                    m_staged.clear();
                    m_additions.clear();
                    m_removals.clear();
                    m_moves.clear();
                    m_renames.clear();
                    m_creates.clear();
                    m_newPlaylists.clear();
                    m_trackDeletes.clear();
                    m_madeWhereMissing.clear();
                    m_requests.clear();
                    m_folderDeletes.clear();
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
            });
        }
    }
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick has no edit session open."));
        return false;
    }
    m_session->setLibraryPaths(rekordboxPath, enginePath);
    if (m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return false;
    }
    return true;
}

QStringList PlaylistEditController::importMadePlaylists() const
{
    QStringList names;
    if (!m_session) {
        return names;
    }
    const QString prefix = CreatePlaylistChange::importIdFor(std::string());
    for (const QString &id : m_session->pendingIds()) {
        if (id.startsWith(prefix)) {
            const QString name = id.mid(prefix.size());
            if (!name.isEmpty() && !names.contains(name)) {
                names << name;
            }
        }
    }
    return names;
}

QStringList PlaylistEditController::newPlaylists() const
{
    QStringList names = m_newPlaylists;
    for (const QString &name : importMadePlaylists()) {
        if (!names.contains(name)) {
            names << name;
        }
    }
    return names;
}

void PlaylistEditController::followSession(const QString &rekordboxPath, const QString &enginePath)
{
    if (rekordboxPath.isEmpty() && enginePath.isEmpty()) {
        return;
    }
    // Only listens: no library paths are set and no refusal is raised.
    auto *registry = EditSessionRegistry::instance();
    if (registry->sessionFor(registry->libraryIdForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath))
        != m_session) {
        // attachSession raises a refusal for a writing session; this call
        // is no edit, so the page keeps the message it had.
        const QString before = m_errorMessage;
        attachSession(rekordboxPath, enginePath);
        if (m_errorMessage != before) {
            setErrorMessage(before);
        }
    }
}

namespace
{
bool isTreeEditId(const QString &id)
{
    return id.startsWith(MovePlaylistChange::idFor({})) || id.startsWith(CreateFolderChange::idFor(std::string()))
           || id.startsWith(DeleteFolderChange::idFor(std::string()))
           || id.startsWith(ReorderPlaylistsChange::idFor({}));
}

// `inner` is `outer` or lies inside it, by titles.
bool titlesWithin(const std::vector<std::string> &inner, const std::vector<std::string> &outer)
{
    return !outer.empty() && inner.size() >= outer.size() && std::equal(outer.begin(), outer.end(), inner.begin());
}
}  // namespace

bool PlaylistEditController::treeEditWaiting() const
{
    const QStringList ids = m_session ? m_session->pendingIds() : QStringList();
    return std::any_of(ids.begin(), ids.end(), isTreeEditId)
           || std::any_of(m_staged.begin(), m_staged.end(), isTreeEditId);
}

QString PlaylistEditController::treeNameConflict(const QStringList &names) const
{
    // Save writes the other playlist edits first and the moves and new
    // folders after them, over the tree those leave. A move or new folder
    // names the tree as it is once the edits staged before it are written;
    // an edit staged after it that makes, renames or deletes a name it
    // relies on would be written ahead of it, and leave it nothing to move,
    // the wrong playlist to move, or a name taken. Any page's tree edit:
    // the session saves every page's edits in one Save.
    if (!m_session) {
        return {};
    }
    for (const QString &name : names) {
        if (const QString refusal = folderDeleteRefusal({name}, QStringLiteral("An edit of \"%1\"").arg(name));
            !refusal.isEmpty()) {
            return refusal;
        }
    }
    for (const auto &change : m_session->pendingChanges()) {
        if (!change->reshapesPlaylistTree()) {
            continue;
        }
        for (const QString &t : change->playlistNamesReliedOn()) {
            for (const QString &name : names) {
                if (!name.isEmpty() && !t.isEmpty() && within(t, name)) {
                    // A folder's new order names every playlist in it (#384).
                    if (const auto *order = dynamic_cast<const ReorderPlaylistsChange *>(change.get())) {
                        QStringList folder;
                        for (const auto &title : order->folder()) {
                            folder << QString::fromStdString(title);
                        }
                        const QString spoken = folder.isEmpty()
                                                   ? QStringLiteral("the top level")
                                                   : QStringLiteral("\"%1\"").arg(folder.join(QLatin1Char('/')));
                        return QStringLiteral("\"%1\" cannot change now: the new order of %2 is waiting to be saved, "
                                              "and it names that playlist. Save or undo the new order of %2 first "
                                              "(Discard undoes it), then try again.")
                            .arg(name, spoken);
                    }
                    return QStringLiteral("\"%1\" cannot change now: a folder move or a new folder waiting to be "
                                          "saved relies on that name. Save or discard the waiting edit first, then "
                                          "try again.")
                        .arg(name);
                }
            }
        }
    }
    return {};
}

QString PlaylistEditController::movedFolderTakes(const QString &name, const QString &from) const
{
    if (!m_session) {
        return {};
    }
    for (const auto &change : m_session->pendingChanges()) {
        for (const QString &folder : change->playlistFoldersMoved()) {
            // Renamed inside that folder, it keeps its place there.
            if (name != folder && within(name, folder) && (from.isEmpty() || !within(from, folder))) {
                return QStringLiteral("\"%1\" cannot be a name now: a folder waiting to be moved will be \"%2\", and what "
                                      "it holds may then read the same. Save or discard that move first, or choose "
                                      "another name.")
                    .arg(name, folder);
            }
        }
    }
    return {};
}

QString PlaylistEditController::newNameReadsAs(const QString &path, bool holdsOthers, const QString &what) const
{
    if (!m_session) {
        return {};
    }
    for (const auto &change : m_session->pendingChanges()) {
        if (change->reshapesPlaylistTree()) {
            continue;
        }
        for (const QString &made : change->playlistNamesMade()) {
            if (made == path || (holdsOthers && within(made, path))) {
                return QStringLiteral("%1 cannot be staged now: a playlist waiting to be saved will be named \"%2\", "
                                      "which would read the same as %3. Give that playlist another name, or save or "
                                      "discard it first, then try again.")
                    .arg(what, made,
                         made == path ? QStringLiteral("this one in its folder")
                                      : QStringLiteral("a playlist inside \"%1\"").arg(path));
            }
        }
    }
    return {};
}

QString PlaylistEditController::treeEditReliesOnRemoved(const QStringList &reliedOn, const QString &what) const
{
    // The other way round: a tree edit staged after an edit, of any page,
    // that deletes a name it relies on or renames it away. Save would
    // write that edit first, and the tree edit would then find nothing by
    // that name, or another playlist given it since.
    if (!m_session) {
        return {};
    }
    for (const auto &change : m_session->pendingChanges()) {
        if (change->reshapesPlaylistTree()) {
            continue;
        }
        for (const QString &removed : change->playlistNamesRemoved()) {
            for (const QString &name : reliedOn) {
                if (!name.isEmpty() && !removed.isEmpty() && within(name, removed)) {
                    return QStringLiteral("%1 cannot be staged now: an edit waiting to be saved deletes or renames "
                                          "\"%2\", which it relies on. Save or discard that edit first, then try "
                                          "again.")
                        .arg(what, removed);
                }
            }
        }
    }
    return {};
}

namespace
{
// `there`'s look-alikes in `libraries` alone: a move reaches no other.
PlaylistWhereabouts lookAlikesIn(const PlaylistWhereabouts &there, const QStringList &libraries)
{
    PlaylistWhereabouts near;
    for (const PlaylistWhereabouts::LookAlike &alike : there.lookAlikes) {
        if (libraries.contains(alike.library)) {
            near.lookAlikes.push_back(alike);
        }
    }
    return near;
}
}  // namespace

bool PlaylistEditController::movePlaylist(const QString &rekordboxPath, const QString &enginePath,
                                          const QStringList &playlistTitles, const QStringList &parentTitles,
                                          const QString &beforeSibling)
{
    return movePlaylistWithRefusal(rekordboxPath, enginePath, playlistTitles, parentTitles, beforeSibling, nullptr);
}

// movePlaylist, with `onRefused` called wherever the move is refused --
// at once, or later in the lookup's callback: a caller that staged
// something for the move (createFolderHolding's new folder) takes it back
// then, so a refused move leaves nothing staged.
bool PlaylistEditController::movePlaylistWithRefusal(const QString &rekordboxPath, const QString &enginePath,
                                                     const QStringList &playlistTitles, const QStringList &parentTitles,
                                                     const QString &beforeSibling,
                                                     const std::function<void(const QString &)> &onRefused,
                                                     const std::function<void(const QString &)> &onStaged)
{
    setErrorMessage({});
    // onRefused by value: the lookup's callback can run after this call has
    // returned, and a reference to the parameter would dangle then.
    const auto refuse = [this, onRefused](const QString &why) {
        setErrorMessage(why);
        if (onRefused) {
            onRefused(why);
        }
    };
    if (const QString refusal = oldNameRefusal({playlistTitles.join(QLatin1Char('/')), parentTitles.join(QLatin1Char('/'))}); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    std::vector<std::string> playlist;
    std::vector<std::string> parent;
    for (const QString &t : playlistTitles) {
        playlist.push_back(t.toStdString());
    }
    for (const QString &t : parentTitles) {
        parent.push_back(t.toStdString());
    }
    const std::string before = beforeSibling.toStdString();
    if (playlist.empty() || std::any_of(playlist.begin(), playlist.end(), [](const auto &t) { return t.empty(); })
        || std::any_of(parent.begin(), parent.end(), [](const auto &t) { return t.empty(); })) {
        refuse(QStringLiteral("Seabass was not told which playlist to move, or where to. Choose the "
                              "playlist and a folder, then try again."));
        return false;
    }
    if (titlesWithin(parent, playlist)) {
        refuse(QStringLiteral("\"%1\" cannot go inside itself or one of its own folders. Choose a folder "
                              "outside it.")
                   .arg(playlistTitles.back()));
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        // attachSession said why (no session for these paths, or a save
        // writing): the move is not staged, and whatever was staged for it
        // -- createFolderHolding's new folder -- is taken back through
        // onRefused.
        const QString why = errorMessage();
        const QString next = m_session && m_session->writing()
                                 ? QString()
                                 : QStringLiteral("Open the stick from the stick list, then try again. ");
        refuse(QStringLiteral("Moving \"%1\" was not staged: %2 %3Nothing is waiting to be saved for the move.")
                   .arg(playlistTitles.back(), why, next));
        return false;
    }
    if (importMakes(playlistTitles.join(QLatin1Char('/')))) {
        refuse(QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then move it.")
                   .arg(playlistTitles.back()));
        return false;
    }
    // Moves stack: one id per move asked, each replayed over the tree as
    // the moves before it leave it (in the list and at Save). Counted for
    // the whole app, not per controller: two pages staging a move of one
    // playlist into one session must not share an id, or the second would
    // replace the first.
    static int moveStagings = 0;
    const int staging = ++moveStagings;
    const QString id = MovePlaylistChange::idFor(playlist, staging);
    const QString target = parentTitles.join(QLatin1Char('/'));
    // What this move relies on, as MovePlaylistChange::playlistNamesReliedOn
    // names it.
    const QString targetPrefix = target.isEmpty() ? QString() : target + QLatin1Char('/');
    QStringList reliedOn{playlistTitles.join(QLatin1Char('/')), targetPrefix + playlistTitles.back(), target};
    if (!beforeSibling.isEmpty()) {
        reliedOn << targetPrefix + beforeSibling;
    }
    const QString what = QStringLiteral("Moving \"%1\"").arg(playlistTitles.back());
    if (const QString refusal = folderDeleteRefusal(reliedOn, what); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    if (const QString refusal = treeEditReliesOnRemoved(reliedOn, what); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    lookUp(rekordboxPath, enginePath, playlistTitles.join(QLatin1Char('/')).toStdString(), target.toStdString(),
           [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &into) {
               if (where.onStick.isEmpty()) {
                   refuse(QStringLiteral("This stick has no library to move a playlist in."));
                   return;
               }
               // Two playlists spelling one path: the move would have to
               // guess which one, so it is refused now, as a delete is,
               // rather than staged to fail at Save.
               if (!where.several.isEmpty()) {
                   refuse(ambiguous(playlistTitles.join(QLatin1Char('/')), where.several));
                   return;
               }
               if (!target.isEmpty() && !into.several.isEmpty()) {
                   refuse(ambiguous(target, into.several));
                   return;
               }
               // Asked again: another page may have staged since.
               if (const QString refusal = folderDeleteRefusal(reliedOn, what); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               if (const QString refusal = treeEditReliesOnRemoved(reliedOn, what); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               // Where Engine has the target as a playlist with tracks and
               // does not have this one, "<folder> tracks" goes back to where
               // Seabass had made it for those (#361, #443). Engine is not
               // written then.
               PlaylistWhereabouts accepting = into;
               if (!parent.empty() && playlist.back() == domain::playlistTracksChildName(parent.back())
                   && !into.folders.isEmpty() && !where.having.contains(QLatin1String("engine"))) {
                   accepting.holdingTracks.removeAll(QStringLiteral("engine"));
               }
               if (const QString refusal = moveTargetRefusal(target, accepting); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               const QString from = playlistTitles.join(QLatin1Char('/'));
               const bool isFolder = !where.folders.isEmpty() || where.holdingOthers.contains(QLatin1String("engine"))
                                     || madeAs(from, true) || (where.having.isEmpty() && treeEditWaiting());
               if (playlistTitles.mid(0, playlistTitles.size() - 1) != parentTitles) {
                   if (const auto theirs = where.titles.find(QStringLiteral("engine"));
                       theirs != where.titles.end() && theirs->second == playlist) {
                       if (const QString refusal = smartlistsRefusalFor(playlistTitles.back(), QStringLiteral("moved"),
                                                                        where.having, where);
                           !refusal.isEmpty()) {
                           refuse(refusal);
                           return;
                       }
                   }
                   if (const QString refusal = newNameReadsAs(targetPrefix + playlistTitles.back(), isFolder, what);
                       !refusal.isEmpty()) {
                       refuse(refusal);
                       return;
                   }
               }
               const auto stageMove = [=, this]() {
                   auto change = std::make_unique<MovePlaylistChange>(rekordboxPath, enginePath, playlist, parent,
                                                                      before, where.onStick, staging);
                   change->movesFolder(isFolder);
                   if (!m_session->stage(std::move(change))) {
                       // The session refused the change itself: the stick
                       // locked by another Seabass, or another page's edits
                       // (one library is edited by one page at a time). Say
                       // what happened, why and what next, and take back
                       // whatever was staged for the move through onRefused
                       // (createFolderHolding's folder).
                       QString why;
                       QString next;
                       if (m_session->writing()) {
                           why = m_session->writeRefusalText();
                       } else if (m_session->editsBrowsedBackup()) {
                           why = QStringLiteral("this is a backup being browsed, and a backup is never changed");
                           next = QStringLiteral("Make the move on the stick itself. ");
                       } else if (const QString libraryId = libraryIdFor(rekordboxPath, enginePath);
                                  EditSessionRegistry::instance()->isLockedByOther(libraryId)) {
                           why = QStringLiteral("another Seabass has the stick locked");
                           next = QStringLiteral("Remove the lock in the stick's lock dialog, or wait for the other "
                                                 "Seabass to finish, then try again. ");
                       } else {
                           why = QStringLiteral("another page is editing this stick's playlists now");
                           next = QStringLiteral("Save or discard that page's edits, then try again. ");
                       }
                       refuse(QStringLiteral("Moving \"%1\" into \"%2\" was not staged: %3 %4Nothing is waiting "
                                             "to be saved for the move.")
                                  .arg(playlistTitles.back(),
                                       target.isEmpty() ? QStringLiteral("the top level") : target, why, next));
                       return;
                   }
                   m_staged.insert(id);
                   record(id, {QStringLiteral("move-playlist"), playlistTitles.join(PlaylistFileSeparator), QString(),
                               parentTitles.join(PlaylistFileSeparator), -1, beforeSibling});
                   if (m_replaying) {
                       // An order kept as one drop with this move finds it
                       // here.
                       m_replayMoves[playlistTitles.join(PlaylistFileSeparator)] = id;
                   }
                   ++m_pendingRevision;
                   emit pendingChanged();
                   if (onStaged) {
                       onStaged(id);
                   }
               };
               if (playlistTitles.mid(0, playlistTitles.size() - 1) == parentTitles) {
                   stageMove();  // within its own folder: it is the one of that title there
                   return;
               }
               // Into another folder that already holds one of its title,
               // in a library holding it: Save would refuse the whole move
               // (and the save with it), so it is refused now. Found by
               // titles: a "/" in one (#324) is no level.
               std::vector<std::string> landedTitles = parent;
               landedTitles.push_back(playlist.back());
               lookUpByTitles(rekordboxPath, enginePath, landedTitles,
                      [=, this](const PlaylistWhereabouts &there) {
                          if (const QString refusal =
                                  moveIntoTwinRefusal(playlistTitles.back(), parentTitles, where.having, there);
                              !refusal.isEmpty()) {
                              refuse(refusal);
                              return;
                          }
                          // Asked again: another page may have staged since.
                          if (const QString refusal = folderDeleteRefusal(reliedOn, what); !refusal.isEmpty()) {
                              refuse(refusal);
                              return;
                          }
                          if (const QString refusal = treeEditReliesOnRemoved(reliedOn, what); !refusal.isEmpty()) {
                              refuse(refusal);
                              return;
                          }
                          stageMove();
                          // One there differing only in capitals (#512) is
                          // moved beside, and said.
                          if (const std::string capitals = capitalsOnlyWords(
                                  lookAlikesIn(there, where.having),
                                  "\"" + playlistTitles.back().toStdString()
                                      + "\" is moved beside it when you Save. If you meant to keep them apart, "
                                        "take the move back.");
                              !capitals.empty()) {
                              notifyLookAlike(QString::fromStdString(capitals));
                          }
                      },
                      refuse);
           },
           /*withReach=*/false, refuse, {}, /*folderReach=*/false, /*withSmartlists=*/true);
    return true;
}

bool PlaylistEditController::reorderPlaylists(const QString &rekordboxPath, const QString &enginePath,
                                              const QStringList &folderTitles, const QStringList &orderTitles,
                                              const QString &draggedTitle)
{
    return reorderPlaylistsWithRefusal(rekordboxPath, enginePath, folderTitles, orderTitles, draggedTitle, nullptr);
}

bool PlaylistEditController::reorderPlaylistsWithRefusal(const QString &rekordboxPath, const QString &enginePath,
                                                         const QStringList &folderTitles, const QStringList &orderTitles,
                                                         const QString &draggedTitle,
                                                         const std::function<void(const QString &)> &onRefused,
                                                         const QStringList &pairedMove)
{
    setErrorMessage({});
    const auto refuse = [this, onRefused](const QString &why) {
        setErrorMessage(why);
        if (onRefused) {
            onRefused(why);
        }
    };
    if (const QString refusal = oldNameRefusal({folderTitles.join(QLatin1Char('/'))}); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    const QString folderPath = folderTitles.join(QLatin1Char('/'));
    const QString spoken = folderTitles.isEmpty() ? QStringLiteral("the top level")
                                                  : QStringLiteral("\"%1\"").arg(folderPath);
    const auto empty = [](const QString &t) { return t.isEmpty(); };
    if (orderTitles.isEmpty() || draggedTitle.isEmpty() || !orderTitles.contains(draggedTitle)
        || std::any_of(orderTitles.begin(), orderTitles.end(), empty)
        || std::any_of(folderTitles.begin(), folderTitles.end(), empty)) {
        refuse(QStringLiteral("Seabass was not told the new order of the playlists. Drag the playlist again."));
        return false;
    }
    // Two of one title in the order: which is which cannot be told in
    // the other libraries, and Save would leave the folder as it is
    // everywhere (condition 4 of #384), so it is refused now.
    for (qsizetype i = 0; i < orderTitles.size(); ++i) {
        if (orderTitles.indexOf(orderTitles.at(i)) != i) {
            refuse(QStringLiteral("The new order of %1 was not staged: two playlists there are called \"%2\", and "
                                  "Seabass cannot tell them apart in every library. Rename one of them, then drag "
                                  "again.")
                       .arg(spoken, orderTitles.at(i)));
            return false;
        }
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        const QString why = errorMessage();
        refuse(QStringLiteral("The new order of %1 was not staged: %2 Nothing is waiting to be saved for it.")
                   .arg(spoken, why));
        return false;
    }
    std::vector<std::string> folder;
    for (const QString &t : folderTitles) {
        folder.push_back(t.toStdString());
    }
    std::vector<std::string> order;
    for (const QString &t : orderTitles) {
        order.push_back(t.toStdString());
    }
    const QString id = ReorderPlaylistsChange::idFor(folder);
    const QString prefix = folderPath.isEmpty() ? QString() : folderPath + QLatin1Char('/');
    if (importMakes(prefix + draggedTitle)) {
        refuse(QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then move it.")
                   .arg(draggedTitle));
        return false;
    }
    // What the order relies on, as ReorderPlaylistsChange names it.
    QStringList reliedOn;
    if (!folderPath.isEmpty()) {
        reliedOn << folderPath;
    }
    for (const QString &t : orderTitles) {
        reliedOn << prefix + t;
    }
    const QString what = QStringLiteral("The new order of %1").arg(spoken);
    if (const QString refusal = folderDeleteRefusal(reliedOn, what); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    if (const QString refusal = treeEditReliesOnRemoved(reliedOn, what); !refusal.isEmpty()) {
        refuse(refusal);
        return false;
    }
    const QString shown = shownForEdit();
    // The dragged row where it lands: two playlists of its name there in
    // a library would leave the order to a guess, so it is refused now,
    // as a move is. Found by its titles: a "/" in one (#324) is no level.
    const QString landed = prefix + draggedTitle;
    std::vector<std::string> landedTitles = folder;
    landedTitles.push_back(draggedTitle.toStdString());
    lookUpByTitles(rekordboxPath, enginePath, landedTitles,
           [=, this](const PlaylistWhereabouts &where) {
               if (where.onStick.isEmpty()) {
                   refuse(QStringLiteral("This stick has no library to put playlists in order in."));
                   return;
               }
               if (!where.several.isEmpty()) {
                   refuse(ambiguous(landed, where.several));
                   return;
               }
               // Two playlists of one title at this level in a library the
               // order is written to: the order is keyed on titles, so Save
               // could only leave it alone (it still would, should the
               // stick change after this). Refused now, where the drop is
               // seen, rather than staged to be skipped.
               if (const QString refusal = levelTwiceRefusal(where, folderTitles); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               if (const QString refusal = folderDeleteRefusal(reliedOn, what); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               if (const QString refusal = treeEditReliesOnRemoved(reliedOn, what); !refusal.isEmpty()) {
                   refuse(refusal);
                   return;
               }
               if (!m_session->stage(std::make_unique<ReorderPlaylistsChange>(rekordboxPath, enginePath, folder, order,
                                                                              draggedTitle.toStdString(), shown,
                                                                              where.onStick))) {
                   QString why;
                   if (m_session->writing()) {
                       why = m_session->writeRefusalText();
                   } else if (m_session->editsBrowsedBackup()) {
                       why = QStringLiteral("this is a backup being browsed, and a backup is never changed. Change "
                                            "the order on the stick itself.");
                   } else {
                       why = QStringLiteral("another page is editing this stick's playlists now. Save or discard "
                                            "that page's edits, then try again.");
                   }
                   refuse(QStringLiteral("The new order of %1 was not staged: %2 Nothing is waiting to be saved for "
                                         "it.")
                              .arg(spoken, why));
                   return;
               }
               m_staged.insert(id);
               // Kept with the move it was dropped with, if any (`anyway`,
               // the moved playlist's titles in `titles`): a replay stages
               // both or neither.
               record(id, {QStringLiteral("order-playlists"), folderTitles.join(PlaylistFileSeparator), QString(),
                           orderTitles.join(PlaylistFileSeparator), -1, draggedTitle, !pairedMove.isEmpty(),
                           pairedMove.join(PlaylistFileSeparator), shown});
               ++m_pendingRevision;
               emit pendingChanged();
           },
           refuse);
    return true;
}

bool PlaylistEditController::movePlaylistInOrder(const QString &rekordboxPath, const QString &enginePath,
                                                 const QStringList &playlistTitles, const QStringList &parentTitles,
                                                 const QStringList &orderTitles)
{
    if (playlistTitles.isEmpty()) {
        setErrorMessage(QStringLiteral("Seabass was not told which playlist to move. Drag the playlist again."));
        return false;
    }
    const QString dragged = playlistTitles.back();
    const QString into = parentTitles.isEmpty() ? QStringLiteral("the top level")
                                                : QStringLiteral("\"%1\"").arg(parentTitles.join(QLatin1Char('/')));
    // Moved in last first; the folder's order after it, once the move is
    // staged. A refused order takes the move back, in the session it was
    // staged in.
    return movePlaylistWithRefusal(
        rekordboxPath, enginePath, playlistTitles, parentTitles, QString(), nullptr,
        [this, rekordboxPath, enginePath, playlistTitles, parentTitles, orderTitles, dragged,
         into](const QString &moveId) {
            QPointer<LibraryEditSession> stagedIn = m_session;
            reorderPlaylistsWithRefusal(
                rekordboxPath, enginePath, parentTitles, orderTitles, dragged,
                [this, moveId, stagedIn, dragged, into](const QString &why) {
                    unstageIn(stagedIn, moveId);
                    setErrorMessage(why + QStringLiteral(" Moving \"%1\" into %2 is not staged either, so nothing "
                                                         "is waiting to be saved for this drop.")
                                              .arg(dragged, into));
                },
                playlistTitles);
        });
}

QString PlaylistEditController::moveIntoTwinRefusal(const QString &title, const QStringList &parentTitles,
                                                   const QStringList &having, const PlaylistWhereabouts &there) const
{
    QStringList clash;
    for (const QString &library : having) {
        if (there.having.contains(library)) {
            clash << library;
        }
    }
    if (clash.isEmpty()) {
        // The same name there with its accents stored another way (#512),
        // in a library the move reaches: two that look alike side by side.
        const std::string same = sameNameWords(
            lookAlikesIn(there, having), "\"" + title.toStdString()
                                             + "\" is not moved there. Rename one of the two first, or move it "
                                               "somewhere else.");
        return QString::fromStdString(same);
    }
    const QString target = parentTitles.join(QLatin1Char('/'));
    const QString place = target.isEmpty() ? QStringLiteral("The top level")
                                           : QStringLiteral("\"%1\"").arg(target);
    const bool folder = !there.folders.isEmpty() || there.holdingOthers.contains(QLatin1String("engine"));
    const QString kind = folder ? QStringLiteral("a folder") : QStringLiteral("a playlist");
    // The stick decides, always: a move staged before this one that takes
    // that one out of the folder is said, but does not let this one
    // through (it may cover other libraries, be undone, or the name be
    // taken again before this one at Save). By titles, never a spelling:
    // a "/" in one is no level (#324).
    std::vector<std::string> taken = toStdTitles(parentTitles);
    taken.push_back(title.toStdString());
    bool vacating = false;
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            const auto *move = dynamic_cast<const MovePlaylistChange *>(change.get());
            if (move != nullptr && move->playlistTitles() == taken && !move->playlistNamesMade().isEmpty()) {
                vacating = true;
                break;
            }
        }
    }
    if (vacating) {
        return QStringLiteral("Not moved: %1 still holds %2 called \"%3\" in %4 until the waiting move of it is "
                              "saved. Save that first, then move this one again.")
            .arg(place, kind, title, spokenNames(clash));
    }
    return QStringLiteral("Not moved: %1 already holds %2 called \"%3\" in %4, and two of one name side by side "
                          "cannot be told apart. Rename one of them, then move it again.")
        .arg(place, kind, title, spokenNames(clash));
}

QString PlaylistEditController::moveTargetRefusal(const QString &target, const PlaylistWhereabouts &into) const
{
    if (target.isEmpty()) {
        return {};  // the top level takes anything
    }
    // A folder Browse shows by the name a staged rename gives it, or one
    // inside it: the stick has it under the old name until Save, so the
    // tree edit waits for that (#405).
    if (const QString refusal = renamedTargetRefusal(target); !refusal.isEmpty()) {
        return refusal;
    }
    // What the person made it as in this session decides, on every
    // library: Engine DJ cannot tell an empty folder from an empty
    // playlist by the row itself.
    if (madeAs(target, true)) {
        return {};
    }
    if (madeAs(target, false)) {
        return QStringLiteral("\"%1\" was made as a playlist, and a playlist holds tracks, not other playlists. "
                              "To group playlists, make a folder and move them into that.")
            .arg(target);
    }
    // A playlist waiting to be created, by any page: a playlist still,
    // once saved. On Engine alone the empty row it becomes would take the
    // move and turn into a folder.
    if (m_session) {
        const std::string path = target.toStdString();
        const QString created = CreatePlaylistChange::idFor(path);
        const QString imported = CreatePlaylistChange::importIdFor(path);
        const QStringList ids = m_session->pendingIds();
        if (ids.contains(created) || ids.contains(imported)) {
            return QStringLiteral("\"%1\" is a new playlist, and a playlist holds tracks, not other playlists. To "
                                  "group playlists, make a folder and move them into that.")
                .arg(target);
        }
    }
    // The stick as it is says what the target is only while no move or new
    // folder waits: those change the tree first, and Save asks again over
    // the tree they leave, with the same rules.
    if (treeEditWaiting()) {
        return {};
    }
    if (into.having.isEmpty()) {
        return QStringLiteral("There is no folder \"%1\" on the stick. Create it first, then move into it.").arg(target);
    }
    QStringList playlists;
    for (const QString &library : into.having) {
        if (library != QLatin1String("engine") && !into.folders.contains(library)) {
            playlists << library;
        }
    }
    if (!playlists.isEmpty()) {
        return QStringLiteral("\"%1\" is a playlist in %2, not a folder, and a playlist takes only tracks. Choose a "
                              "folder to move into.")
            .arg(target, spokenNames(playlists));
    }
    if (into.holdingTracks.contains(QLatin1String("engine"))) {
        return into.holdingOthers.contains(QLatin1String("engine"))
                   ? QStringLiteral("\"%1\" holds tracks as well as playlists in Engine, and Seabass leaves such a "
                                    "row as it is. Choose a folder to move into.")
                         .arg(target)
                   : QStringLiteral("\"%1\" is a playlist with tracks in Engine, not a folder, and a playlist takes "
                                    "only tracks. Choose a folder to move into.")
                         .arg(target);
    }
    return {};
}

bool PlaylistEditController::createFolder(const QString &rekordboxPath, const QString &enginePath, const QString &name,
                                          const QStringList &parentTitles)
{
    return createFolderImpl(rekordboxPath, enginePath, name, parentTitles, {});
}

bool PlaylistEditController::createFolderHolding(const QString &rekordboxPath, const QString &enginePath,
                                                 const QString &name, const QStringList &parentTitles,
                                                 const QStringList &moveTitles)
{
    return createFolderImpl(rekordboxPath, enginePath, name, parentTitles, moveTitles);
}

bool PlaylistEditController::createFolderImpl(const QString &rekordboxPath, const QString &enginePath, const QString &name,
                                              const QStringList &parentTitles, const QStringList &moveTitles)
{
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({parentTitles.join(QLatin1Char('/'))}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    QString why;
    const QString folder =
        nameWithoutSlash(name, slashOrSemicolonRefusal(QStringLiteral("A folder name cannot hold \"/\" or \";\"")), why);
    if (folder.isEmpty()) {
        setErrorMessage(why);
        return false;
    }
    if (!moveTitles.isEmpty()
        && std::any_of(moveTitles.begin(), moveTitles.end(), [](const QString &t) { return t.isEmpty(); })) {
        setErrorMessage(QStringLiteral("Seabass was not told which playlist to move, or where to. Choose the "
                                       "playlist and a folder, then try again."));
        return false;
    }
    std::vector<std::string> parent;
    for (const QString &t : parentTitles) {
        if (t.isEmpty()) {
            setErrorMessage(QStringLiteral("Seabass was not told which folder to create \"%1\" in. Choose the folder "
                                           "again, then create it.")
                                .arg(folder));
            return false;
        }
        parent.push_back(t.toStdString());
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    // The folder's place: its parent's titles, then its name, as the
    // change and the list name it.
    const QString target = parentTitles.join(QLatin1Char('/'));
    const QString spoken = target.isEmpty() ? folder : target + QLatin1Char('/') + folder;
    const std::string path = spoken.toStdString();
    const QString id = CreateFolderChange::idFor(path);
    // Where a person reads the name being looked for.
    const QString level =
        target.isEmpty() ? QStringLiteral("at the top level") : QStringLiteral("in \"%1\"").arg(target);
    QStringList reliedOn{spoken};
    if (!target.isEmpty()) {
        reliedOn << target;
    }
    const auto taken = [=, this]() -> QString {
        if (m_staged.count(id) > 0) {
            return QStringLiteral("The folder \"%1\" is already waiting to be created %2.").arg(folder, level);
        }
        // A playlist of that name waiting to be created, by any page: Save
        // would make it first, and the folder would find its name taken.
        if (m_session) {
            const QStringList ids = m_session->pendingIds();
            if (ids.contains(CreatePlaylistChange::idFor(path)) || ids.contains(CreatePlaylistChange::importIdFor(path))) {
                return QStringLiteral("A new playlist called \"%1\" is already waiting to be created, and a folder "
                                      "cannot share its name. Choose another name for the folder, or discard the "
                                      "new playlist first.")
                    .arg(folder);
            }
        }
        if (const QString refusal = folderDeleteRefusal(reliedOn, QStringLiteral("A new folder \"%1\"").arg(folder));
            !refusal.isEmpty()) {
            return refusal;
        }
        const QString what = QStringLiteral("A new folder \"%1\"").arg(folder);
        if (const QString refusal = newNameReadsAs(spoken, false, what); !refusal.isEmpty()) {
            return refusal;
        }
        return treeEditReliesOnRemoved(reliedOn, what);
    };
    if (const QString refusal = taken(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUp(rekordboxPath, enginePath, path, target.toStdString(),
           [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &into) {
               if (const QString refusal = taken(); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               if (where.onStick.isEmpty()) {
                   setErrorMessage(QStringLiteral("This stick has no library to add a folder to."));
                   return;
               }
               // The folder it goes into: a move's target rules, so a
               // folder staged in this session takes it too.
               if (!target.isEmpty() && !into.several.isEmpty()) {
                   setErrorMessage(ambiguous(target, into.several));
                   return;
               }
               if (const QString refusal = moveTargetRefusal(target, into); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               // The folder it goes into, in every library on the stick:
               // Save makes it in all of them or in none. Asked as
               // moveTargetRefusal asks, over the stick as it is.
               if (!target.isEmpty() && !madeAs(target, true) && !treeEditWaiting()) {
                   QStringList lacking;
                   for (const QString &library : where.onStick) {
                       if (!into.having.contains(library) && !into.unreadable.contains(library)) {
                           lacking << library;
                       }
                   }
                   if (!lacking.isEmpty()) {
                       setErrorMessage(QStringLiteral("\"%1\" is a folder in %2 but there is no \"%1\" in %3, so Save "
                                                      "could not make the new folder in every library and would "
                                                      "refuse it. Choose a folder every library on the stick has, "
                                                      "or make the new folder at the top level.")
                                           .arg(target, spokenNames(into.having), spokenNames(lacking)));
                       return;
                   }
               }
               // A playlist of that name at that level of rekordbox or
               // OneLibrary: refused here already.
               QStringList playlists;
               for (const QString &library : where.having) {
                   if (library != QLatin1String("engine") && !where.folders.contains(library)) {
                       playlists << library;
                   }
               }
               if (!playlists.isEmpty()) {
                   setErrorMessage(QStringLiteral("There is already a playlist \"%1\" %2 (in %3). Rename it, or "
                                                  "choose another name for the folder.")
                                       .arg(folder, level, displayNames(playlists)));
                   return;
               }
               // A playlist or folder of the same name with its accents
               // stored another way (#512): a second one beside it would
               // look the same, so refused.
               if (const std::string same = sameNameWords(where, "Choose another name for the folder."); !same.empty()) {
                   setErrorMessage(QString::fromStdString(same));
                   return;
               }
               // Engine DJ's row of that name, as Save tells it apart: one
               // holding tracks is a playlist; one holding playlists only is
               // the folder already; an empty one is the folder where
               // rekordbox or OneLibrary has that folder, and a name clash
               // where nothing else says what it is. Asked here only while
               // no move or new folder waits: those change the tree before
               // this one replays, and Save asks again over the tree they
               // leave.
               if (where.having.contains(QLatin1String("engine")) && !treeEditWaiting()) {
                   if (where.holdingTracks.contains(QLatin1String("engine"))) {
                       setErrorMessage(QStringLiteral("There is already a playlist \"%1\" with tracks in Engine %2. "
                                                      "Rename it, or choose another name for the folder.")
                                           .arg(folder, level));
                       return;
                   }
                   if (!where.holdingOthers.contains(QLatin1String("engine")) && where.folders.isEmpty()) {
                       setErrorMessage(productName(domain::product_names::kEngineDj)
                                       + QStringLiteral(" already has \"%1\" %2. Choose another name for the "
                                                         "folder.")
                                           .arg(folder, level));
                       return;
                   }
               }
               if (!m_session->stage(std::make_unique<CreateFolderChange>(rekordboxPath, enginePath,
                                                                          folder.toStdString(), where.onStick, parent))) {
                   return;
               }
               m_staged.insert(id);
               record(id, {QStringLiteral("create-folder"), folder, QString(),
                           parentTitles.join(PlaylistFileSeparator)});
               ++m_pendingRevision;
               emit pendingChanged();
               if (const std::string capitals = capitalsOnlyWords(
                       where, "The folder \"" + folder.toStdString()
                                  + "\" is made beside it when you Save. If you meant that one, take the new folder "
                                    "back and use the one there.");
                   !capitals.empty()) {
                   notifyLookAlike(QString::fromStdString(capitals));
               }
               if (!moveTitles.isEmpty()) {
                   // The row dropped on "New Folder..." goes into the folder
                   // just staged, through the same path as a move asked for
                   // on its own: the folder waits in the session by now, so
                   // the move's target rules see it. Refused there -- the new
                   // folder takes the dragged row's own name, say -- the
                   // folder is unstaged again, so a refused move leaves
                   // neither edit staged, and the message says both.
                   QStringList into = parentTitles;
                   into << folder;
                   // stagedIn by value: attachSession inside the move may have
                   // moved on from the session the folder staged in, and the
                   // unstage has to reach that one.
                   QPointer<LibraryEditSession> stagedIn = m_session;
                   movePlaylistWithRefusal(rekordboxPath, enginePath, moveTitles, into, QString(),
                                           [this, id, folder, stagedIn](const QString &why) {
                                               unstageIn(stagedIn, id);
                                               setErrorMessage(why + QStringLiteral(" The new folder \"%1\" is not "
                                                                                    "staged either, so nothing is waiting "
                                                                                    "to be saved.")
                                                                            .arg(folder));
                                           });
               }
           });
    return true;
}

QVariantList PlaylistEditController::stagedTreeEdits() const
{
    QVariantList edits;
    if (!m_session) {
        return edits;
    }
    // The order Save applies them: the session's, which is the order asked.
    for (const QString &id : m_session->pendingIds()) {
        const auto it = m_requests.find(id);
        if (it == m_requests.end() || m_staged.count(id) == 0) {
            continue;
        }
        const StagedEditRequest &r = it->second;
        if (r.kind == QLatin1String("move-playlist")) {
            edits.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("move")},
                                     {QStringLiteral("titles"), r.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts)},
                                     {QStringLiteral("parent"), r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts)},
                                     {QStringLiteral("before"), r.newName}});
        } else if (r.kind == QLatin1String("order-playlists")) {
            edits.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("order")},
                                     {QStringLiteral("parent"), r.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts)},
                                     {QStringLiteral("order"), r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts)},
                                     {QStringLiteral("dragged"), r.newName}});
        } else if (r.kind == QLatin1String("create-folder")) {
            edits.append(QVariantMap{{QStringLiteral("kind"), QStringLiteral("folder")},
                                     {QStringLiteral("name"), r.playlist},
                                     {QStringLiteral("parent"), r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts)}});
        }
    }
    return edits;
}

PlaylistEditController::FolderPlan PlaylistEditController::planFolder(const QString &path,
                                                                     const PlaylistWhereabouts &where) const
{
    FolderPlan plan;
    const FolderContents *c = where.folder.get();
    if (!c || c->having.isEmpty()) {
        plan.refusal = treeEditWaiting()
                           ? QStringLiteral("No library on the stick has a folder \"%1\" yet. Save the folder edits "
                                            "waiting first, then delete it.")
                                 .arg(path)
                           : QStringLiteral("No library on the stick has a folder \"%1\", so there is nothing to "
                                            "delete; it may have gone or been renamed since the stick was read. "
                                            "Open Browse Library again, then choose the folder once more.")
                                 .arg(path);
        return plan;
    }
    if (!c->several.isEmpty()) {
        plan.refusal = ambiguous(QString::fromStdString(c->severalPath), c->several);
        return plan;
    }
    const QString engine = QStringLiteral("engine");
    for (const FolderContents::Node &node : c->nodes) {
        QStringList folderOther;
        QStringList playlistOther;
        for (const QString &l : node.folderIn) {
            if (l != engine) {
                folderOther << l;
            }
        }
        for (const QString &l : node.playlistIn) {
            if (l != engine) {
                playlistOther << l;
            }
        }
        const QString spoken = QString::fromStdString(node.path);
        bool folder = false;
        bool mixed = false;
        if (!folderOther.isEmpty()) {
            folder = true;
            mixed = !playlistOther.isEmpty();
        } else if (!playlistOther.isEmpty()) {
            mixed = node.folderIn.contains(engine);
        } else {
            // Engine alone: a row holding others is a folder; an empty one
            // is what the person made it as, a playlist otherwise.
            folder = node.folderIn.contains(engine) || madeAs(spoken, true);
        }
        if (mixed) {
            plan.refusal = QStringLiteral("\"%1\" is a folder in one library and a playlist in another, so Seabass "
                                          "cannot tell what deleting it would take. Delete or move it on its own "
                                          "first, then delete the folder.")
                               .arg(spoken);
            return plan;
        }
        // Engine's row of it lists tracks: deleting it as a folder would
        // take that track list along, unasked.
        if (folder && node.engineTracks) {
            plan.refusal =
                !folderOther.isEmpty() && !node.folderIn.contains(engine)
                    ? QStringLiteral("\"%1\" is a folder in %2 but a playlist with tracks in Engine, so deleting the "
                                     "folder would delete that playlist and its track list without asking. Delete or "
                                     "rename that playlist on its own first, then delete the folder.")
                          .arg(spoken, spokenNames(folderOther))
                : node.folderIn.contains(engine)
                    ? QStringLiteral("\"%1\" holds tracks as well as playlists in Engine, and Seabass leaves such a "
                                     "row as it is, so deleting the folder would take its track list along. Move its "
                                     "tracks or playlists out of it first, then delete the folder.")
                          .arg(spoken)
                    : QStringLiteral("\"%1\" lists tracks in Engine, so deleting it as a folder would take its "
                                     "track list along. Delete it with the playlist's menu instead.")
                          .arg(spoken);
            return plan;
        }
        FolderStep step{node.titles, node.path, node.folderIn + node.playlistIn};
        (folder ? plan.folders : plan.playlists).push_back(std::move(step));
    }
    if (plan.folders.empty() || plan.folders.front().path != path.toStdString()) {
        plan.refusal = QStringLiteral("\"%1\" is a playlist, not a folder. Delete it with the playlist's menu.").arg(path);
        return plan;
    }
    // The deepest first: each is empty when its turn comes.
    std::stable_sort(plan.folders.begin(), plan.folders.end(),
                     [](const FolderStep &a, const FolderStep &b) { return a.titles.size() > b.titles.size(); });
    return plan;
}

QString PlaylistEditController::folderDeleteBlocked(const QString &path) const
{
    if (m_staged.count(DeleteFolderChange::idFor(path.toStdString())) > 0) {
        return QStringLiteral("The folder \"%1\" already waits to be deleted, so there is nothing more to stage. "
                              "Save to delete it, or choose Keep this folder in its menu to keep it.")
            .arg(path);
    }
    const QString inside = QStringLiteral("The folder \"%1\" has edits waiting to be saved inside it. Save or discard "
                                          "them first, then delete it.")
                               .arg(path);
    if (!editsAddressing(path).empty()) {
        return inside;
    }
    // By the path alone, here and below: a top-level playlist titled
    // "Folder/Name" counts as inside "Folder" too. Only a delete is refused
    // for it, and only until the next Save.
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) > 0 && (within(r.path, path) || within(r.to, path))) {
            return inside;
        }
    }
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            const QString edited = change->playlistEdited();
            if (!edited.isEmpty() && within(edited, path)) {
                return inside;
            }
            const QStringList removed = change->playlistNamesRemoved();
            if (std::any_of(removed.begin(), removed.end(),
                            [&](const QString &n) { return !n.isEmpty() && within(n, path); })) {
                return inside;
            }
            if (change->reshapesPlaylistTree()) {
                const QStringList relied = change->playlistNamesReliedOn();
                if (std::any_of(relied.begin(), relied.end(),
                                [&](const QString &n) { return !n.isEmpty() && within(n, path); })) {
                    return inside;
                }
            }
        }
        for (const QString &id : m_session->pendingIds()) {
            for (const QString &prefix : {CreatePlaylistChange::idFor(std::string()),
                                          CreatePlaylistChange::importIdFor(std::string())}) {
                if (id.startsWith(prefix) && within(id.mid(prefix.size()), path)) {
                    return inside;
                }
            }
        }
    }
    if (const QString refusal = folderDeleteRefusal({path}, QStringLiteral("Deleting the folder \"%1\"").arg(path));
        !refusal.isEmpty()) {
        return refusal;
    }
    if (const QString conflict = treeNameConflict(namesOf(path)); !conflict.isEmpty()) {
        return conflict;
    }
    return treeEditReliesOnRemoved({path}, QStringLiteral("Deleting the folder \"%1\"").arg(path));
}

QString PlaylistEditController::folderDeleteRefusal(const QStringList &names, const QString &what) const
{
    // A folder staged for deletion, by any page, takes everything in it:
    // nothing may be moved, made, renamed or deleted in it meanwhile, or
    // the folder would not be empty when its turn comes.
    if (!m_session) {
        return {};
    }
    const QString prefix = DeleteFolderChange::idFor(std::string());
    for (const QString &id : m_session->pendingIds()) {
        if (!id.startsWith(prefix)) {
            continue;
        }
        const QString folder = id.mid(prefix.size());
        for (const QString &name : names) {
            if (!name.isEmpty() && within(name, folder)) {
                return QStringLiteral("%1 cannot be staged now: the folder \"%2\" waits to be deleted. Keep the folder "
                                      "first (its menu, Keep this folder), then try again.")
                    .arg(what, folder);
            }
        }
    }
    return {};
}

QString PlaylistEditController::trackEditGoingRefusal(const QStringList &names, const QString &what) const
{
    // First, as its delete stages one for each playlist in it: what to
    // keep is the folder.
    if (const QString refusal = folderDeleteRefusal(names, what); !refusal.isEmpty() || !m_session) {
        return refusal;
    }
    // Staged by any page. The edit would come after the delete, find no
    // playlist and stop the whole save.
    const QStringList staged = m_session->pendingIds();
    for (const QString &name : names) {
        if (!name.isEmpty() && staged.contains(DeletePlaylistChange::idFor(name.toStdString()))) {
            return QStringLiteral("%1 cannot be staged now: the playlist \"%2\" is to be deleted when you Save. Keep "
                                  "the playlist first (its menu, Keep this playlist), then try again.")
                .arg(what, name);
        }
    }
    return {};
}

bool PlaylistEditController::planFolderDelete(const QString &rekordboxPath, const QString &enginePath,
                                              const QStringList &titles)
{
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({titles.join(QLatin1Char('/'))}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    std::vector<std::string> folder;
    for (const QString &t : titles) {
        folder.push_back(t.toStdString());
    }
    if (folder.empty() || std::any_of(folder.begin(), folder.end(), [](const auto &t) { return t.empty(); })) {
        setErrorMessage(QStringLiteral("Seabass was not told which folder to delete. Choose the folder again, then "
                                       "delete it."));
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const QString path = titles.join(QLatin1Char('/'));
    if (const QString refusal = folderDeleteBlocked(path); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUpFolder(rekordboxPath, enginePath, folder, [=, this](const PlaylistWhereabouts &where) {
        const FolderPlan plan = planFolder(path, where);
        if (!plan.refusal.isEmpty()) {
            setErrorMessage(plan.refusal);
            return;
        }
        emit folderDeletePlanned({{QStringLiteral("path"), path},
                                  {QStringLiteral("name"), titles.back()},
                                  {QStringLiteral("titles"), titles},
                                  {QStringLiteral("playlists"), static_cast<int>(plan.playlists.size())},
                                  {QStringLiteral("subfolders"), static_cast<int>(plan.folders.size()) - 1},
                                  // What it holds as the user is shown it:
                                  // handed back to deleteFolder() as is.
                                  {QStringLiteral("contents"), folderEntries(*where.folder)}});
    });
    return true;
}

bool PlaylistEditController::deleteFolder(const QString &rekordboxPath, const QString &enginePath,
                                          const QStringList &titles, const QStringList &contents)
{
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({titles.join(QLatin1Char('/'))}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    std::vector<std::string> folder;
    for (const QString &t : titles) {
        folder.push_back(t.toStdString());
    }
    if (folder.empty() || std::any_of(folder.begin(), folder.end(), [](const auto &t) { return t.empty(); })) {
        setErrorMessage(QStringLiteral("Seabass was not told which folder to delete. Choose the folder again, then "
                                       "delete it."));
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const QString path = titles.join(QLatin1Char('/'));
    if (const QString refusal = folderDeleteBlocked(path); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUpFolder(rekordboxPath, enginePath, folder, [=, this](const PlaylistWhereabouts &where) {
        // Asked again: another page may have staged since.
        if (const QString refusal = folderDeleteBlocked(path); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        const FolderPlan plan = planFolder(path, where);
        if (!plan.refusal.isEmpty()) {
            setErrorMessage(plan.refusal);
            return;
        }
        // The delete was chosen for what the folder held then: anything
        // in it since, or gone from it, is not taken along unasked.
        const QStringList now = folderEntries(*where.folder);
        if (m_replaying && onlyItsPlaylistsAreGone(contents, now)) {
            // Its own playlists, deleted by the save that stopped before
            // the folder: not something else at work.
            setErrorMessage(QStringLiteral("The playlists inside \"%1\" were deleted by a save that did not finish, "
                                           "and the folder is not. Its delete is not staged again. To bring the "
                                           "playlists back, use Undo Last Save; to delete the folder, choose Delete "
                                           "folder again.")
                                .arg(path));
            return;
        }
        if (const QString drift = folderDrift(contents, now); !drift.isEmpty()) {
            setErrorMessage(QStringLiteral("The folder \"%1\" is not as it was when you chose to delete it: %2. Nothing "
                                           "is staged. Choose Delete folder again to see what it holds.")
                                .arg(path, drift));
            return;
        }
        // Each change looks again before the save writes: the stick may
        // change between now and then.
        auto guard = std::make_shared<FolderDeleteGuard>();
        guard->pioneerRoot = rekordboxPath;
        guard->enginePath = enginePath;
        guard->titles = folder;
        guard->expected = now;
        for (const FolderStep &step : plan.folders) {
            guard->folderPaths << QString::fromStdString(step.path);
        }
        for (const FolderStep &step : plan.playlists) {
            guard->playlistIds << DeletePlaylistChange::idFor(step.path);
        }
        // All of it or nothing: one refused by the session takes back the
        // ones staged before it.
        std::vector<QString> ids;
        const auto rollBack = [&]() {
            for (const QString &id : ids) {
                m_session->unstage(id);
            }
        };
        for (const FolderStep &step : plan.playlists) {
            auto change = std::make_unique<DeletePlaylistChange>(rekordboxPath, enginePath, step.path, step.libraries);
            change->onlyOf(domain::PlaylistPath::of(step.titles));
            change->guardFolder(guard);
            if (!m_session->stage(std::move(change))) {
                rollBack();
                return;  // the session reported why
            }
            ids.push_back(DeletePlaylistChange::idFor(step.path));
        }
        for (const FolderStep &step : plan.folders) {
            auto change = std::make_unique<DeleteFolderChange>(rekordboxPath, enginePath, step.titles, step.libraries);
            change->guardFolder(guard);
            if (!m_session->stage(std::move(change))) {
                rollBack();
                return;
            }
            ids.push_back(DeleteFolderChange::idFor(step.path));
        }
        m_staged.insert(ids.begin(), ids.end());
        m_folderDeletes[path] = ids;
        // Kept over a crash as the one call that staged it all, with what
        // the folder held: made again, it is refused when the folder is
        // not as the user saw it.
        record(DeleteFolderChange::idFor(path.toStdString()),
               {QStringLiteral("delete-folder"), titles.join(PlaylistFileSeparator), QString(),
                now.join(FolderEntriesSeparator), 0});
        ++m_pendingRevision;
        emit pendingChanged();
    });
    return true;
}

void PlaylistEditController::keepFolder(const QString &path)
{
    std::vector<QString> groups;
    for (const auto &[folder, ids] : m_folderDeletes) {
        if (!path.isEmpty() && (within(path, folder) || within(folder, path))) {
            groups.push_back(folder);
        }
    }
    for (const QString &folder : groups) {
        const auto it = m_folderDeletes.find(folder);
        if (it == m_folderDeletes.end()) {
            continue;
        }
        const std::vector<QString> ids = it->second;
        m_folderDeletes.erase(it);
        // The folders first, so no moment leaves a folder staged with
        // its playlists kept.
        for (auto id = ids.rbegin(); id != ids.rend(); ++id) {
            unstage(*id);
        }
    }
}

bool PlaylistEditController::isFolderDeleteStaged(const QString &path) const
{
    if (path.isEmpty()) {
        return false;
    }
    const QString prefix = DeleteFolderChange::idFor(std::string());
    return std::any_of(m_staged.begin(), m_staged.end(), [&](const QString &id) {
        return id.startsWith(prefix) && within(path, id.mid(prefix.size()));
    });
}

bool PlaylistEditController::dropNewFolder(const QString &path)
{
    setErrorMessage({});
    const QString createId = CreateFolderChange::idFor(path.toStdString());
    if (path.isEmpty() || m_staged.count(createId) == 0) {
        return false;
    }
    // What this page made in it or moved into it, and what is below
    // the moved: a name that only spells a path inside it is a playlist
    // beside it whose title holds "/", and its edits stay (#324). A
    // folder made here holds only what is listed with it, nothing from
    // the stick.
    QStringList moved;
    const QStringList holds = newFolderHolds(path, &moved);
    const auto inside = [&](const QString &name) {
        return holds.contains(name) || std::any_of(moved.begin(), moved.end(), [&](const QString &node) {
                   return within(name, node);
               });
    };
    // What relies on it, of this page: taken back with it. Of another
    // page: that page's to take back, so this one refuses. Another page's
    // titles are not known here: whatever it spells inside the folder
    // counts, so a doubt refuses and takes nothing back.
    std::vector<QString> mine;
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            const QString id = change->id();
            if (id == createId) {
                continue;
            }
            QStringList names = change->playlistNamesReliedOn();
            if (const QString edited = change->playlistEdited(); !edited.isEmpty()) {
                names << edited;
            }
            const bool ours = m_staged.count(id) > 0;
            const bool relies = std::any_of(names.begin(), names.end(), [&](const QString &n) {
                return !n.isEmpty() && (ours ? inside(n) : within(n, path));
            });
            if (!relies) {
                continue;
            }
            if (!ours) {
                setErrorMessage(QStringLiteral("The new folder \"%1\" is not taken back: another page has edits "
                                               "waiting that rely on it (%2). Save or discard those first, then try "
                                               "again.")
                                    .arg(path, change->description()));
                return false;
            }
            mine.push_back(id);
        }
    }
    for (const QString &id : editsAddressing(inside)) {
        mine.push_back(id);
    }
    const QStringList newPlaylists = m_newPlaylists;
    for (const QString &name : newPlaylists) {
        if (inside(name)) {
            dropNewPlaylist(name);
        }
    }
    // The latest first: a later edit relies on the earlier ones.
    for (auto id = mine.rbegin(); id != mine.rend(); ++id) {
        unstage(*id);
    }
    unstage(createId);
    return true;
}

bool PlaylistEditController::createPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &name)
{
    setErrorMessage({});
    QString why;
    const QString playlist = playlistName(name, why);
    if (playlist.isEmpty()) {
        setErrorMessage(why);
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const std::string path = playlist.toStdString();
    // By value: the lookup's turn comes after this returns.
    const auto taken = [=, this]() -> QString {
        if (m_staged.count(CreatePlaylistChange::idFor(path)) > 0) {
            return QStringLiteral("\"%1\" is already waiting to be created.").arg(playlist);
        }
        if (const QString conflict = treeNameConflict({playlist}); !conflict.isEmpty()) {
            return conflict;
        }
        if (const QString conflict = movedFolderTakes(playlist); !conflict.isEmpty()) {
            return conflict;
        }
        for (const Rename &r : m_renames) {
            if (r.to == playlist) {
                return QStringLiteral("\"%1\" is the new name of \"%2\" already.").arg(playlist, r.from);
            }
        }
        if (const QString like = stagedLookAlike(playlist, false); !like.isEmpty()) {
            return like + QStringLiteral(" Choose another name.");
        }
        return {};
    };
    if (const QString refusal = taken(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUp(rekordboxPath, enginePath, path, [=, this](const PlaylistWhereabouts &where) {
        // Every way out of here without a stage is a refusal of the name:
        // say so, so a caller holding something for the create's
        // confirmation (createStaged) lets go of it.
        if (const QString refusal = taken(); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            emit createRefused(playlist);
            return;
        }
        if (!where.having.isEmpty()) {
            setErrorMessage(
                QStringLiteral("There is already a playlist or folder that reads \"%1\" (in %2). Choose another name.")
                    .arg(playlist, displayNames(where.having)));
            emit createRefused(playlist);
            return;
        }
        // The same name with its accents stored another way is the name
        // the stick has (#512).
        if (const std::string same = sameNameWords(where, "Choose another name."); !same.empty()) {
            setErrorMessage(QString::fromStdString(same));
            emit createRefused(playlist);
            return;
        }
        if (where.onStick.isEmpty()) {
            setErrorMessage(QStringLiteral("This stick has no library to add a playlist to."));
            emit createRefused(playlist);
            return;
        }
        const QStringList libraries = where.onStick;
        // By its one title: a "/" in the name is no folder's end (#324).
        const auto remake = [=](const std::string &named) -> std::unique_ptr<PendingChange> {
            auto change = std::make_unique<CreatePlaylistChange>(rekordboxPath, enginePath, named, libraries);
            change->makeFoldersFrom({named});
            return change;
        };
        if (!m_session->stage(remake(path))) {
            // The session reported why (another page's edits).
            emit createRefused(playlist);
            return;
        }
        m_staged.insert(CreatePlaylistChange::idFor(path));
        record(CreatePlaylistChange::idFor(path), {QStringLiteral("create"), playlist});
        // One like it but for capitals: made all the same, and said.
        const QString like = stagedLookAlike(playlist, true);
        const std::string capitals = capitalsOnlyWords(
            where, "\"" + path + "\" is made beside it when you Save. If you meant that one, take the new playlist back "
                   "and use the one there.");
        m_creates[playlist] = remake;
        m_newPlaylists << playlist;
        ++m_pendingRevision;
        emit pendingChanged();
        emit createStaged(playlist);
        if (!capitals.empty()) {
            notifyLookAlike(QString::fromStdString(capitals));
        } else if (!like.isEmpty()) {
            notifyLookAlike(like
                            + QStringLiteral(" \"%1\" is made beside it when you Save. If you meant that one, take "
                                             "the new playlist back and use the one there.")
                                  .arg(playlist));
        }
    });
    return true;
}

bool PlaylistEditController::createPlaylistWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                        const QString &name)
{
    setErrorMessage({});
    m_replayNothingNeeded = false;
    QString why;
    const QString playlist =
        nameWithoutSlash(name, slashOrSemicolonRefusal(QStringLiteral("This playlist's name cannot hold \"/\" or \";\"")), why);
    if (playlist.isEmpty()) {
        setErrorMessage(why);
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (const QString refusal = whereMissingRefusal(playlist); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    // Staged already: what is added next goes into it in every library.
    if (isNewPlaylistStaged(playlist)) {
        m_replayNothingNeeded = true;
        return true;
    }
    lookUp(rekordboxPath, enginePath, playlist.toStdString(), [=, this](const PlaylistWhereabouts &where) {
        QString refusal = whereMissingRefusal(playlist);
        if (refusal.isEmpty()) {
            refusal = whereMissingRefusal(playlist, where);
        }
        if (!refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        QStringList lacking;
        for (const QString &library : where.onStick) {
            if (!where.having.contains(library)) {
                lacking << library;
            }
        }
        if (lacking.isEmpty() || isNewPlaylistStaged(playlist)) {
            m_replayNothingNeeded = true;  // in every library: the add goes into it as it is
            return;
        }
        stageCreateWhereMissing(rekordboxPath, enginePath, playlist, lacking, where.having);
    });
    return true;
}

bool PlaylistEditController::stageCreateWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                     const QString &playlist, const QStringList &lacking,
                                                     const QStringList &having)
{
    if (const QString conflict = treeNameConflict({playlist}); !conflict.isEmpty()) {
        setErrorMessage(conflict);
        return false;
    }
    const std::string path = playlist.toStdString();
    const auto remake = [=](const std::string &named) -> std::unique_ptr<PendingChange> {
        auto change = std::make_unique<CreatePlaylistChange>(rekordboxPath, enginePath, named, lacking);
        // By its one title, as a new playlist: renamed before it is made,
        // its name may hold a "/" (#324).
        change->makeFoldersFrom({named});
        return change;
    };
    if (!m_session->stage(remake(path))) {
        return false;  // the session reported why (another page's edits)
    }
    m_staged.insert(CreatePlaylistChange::idFor(path));
    record(CreatePlaylistChange::idFor(path), {QStringLiteral("create-where-missing"), playlist});
    m_creates[playlist] = remake;
    m_newPlaylists << playlist;
    m_madeWhereMissing[playlist] = having;
    ++m_pendingRevision;
    emit pendingChanged();
    return true;
}

QString PlaylistEditController::whereMissingRefusal(const QString &playlist) const
{
    if (const QString refusal =
            folderDeleteRefusal(namesOf(playlist), QStringLiteral("Adding a track to \"%1\"").arg(playlist));
        !refusal.isEmpty()) {
        return refusal;
    }
    // Staged by any page: Save would make the add after the delete.
    const QStringList staged = m_session ? m_session->pendingIds() : QStringList();
    const QStringList names = namesOf(playlist);
    if (isPlaylistStaged(playlist) || std::any_of(names.begin(), names.end(), [&](const QString &name) {
            return staged.contains(DeletePlaylistChange::idFor(name.toStdString()));
        })) {
        return QStringLiteral("\"%1\" is to be deleted when you Save. Keep it first (the row's menu), then add to it.")
            .arg(playlist);
    }
    // Renamed from or to its name: Save would leave it under two names,
    // the libraries the rename reaches under the other.
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) > 0 && (r.path == playlist || r.to == playlist)) {
            return QStringLiteral("\"%1\" is to be renamed \"%2\" when you Save. Keep its name first (the row's "
                                  "menu), then add to it.")
                .arg(r.from, r.to);
        }
        // A new playlist staged under a title with a "/" is one top-level
        // title (#324), not a path into the renamed folder: it is added to
        // as any other.
        const bool title = isNewPlaylistStaged(playlist);
        // Inside a renamed folder by its old name, not on the stick yet
        // (one that is there is in r.inside: oldNameRefusal() says it).
        // Said plainly, before the lookup's own refusal of a path with a
        // "/" (#405).
        if (m_staged.count(r.id) > 0 && !title && within(playlist, r.path) && playlist != r.path
            && !r.inside.contains(playlist) && !r.gives(playlist)) {
            return QStringLiteral("\"%1\" is in \"%2\", which waits to be renamed \"%3\". Save first, then add "
                                  "to \"%4\".")
                .arg(playlist, r.path, r.to, r.to + playlist.mid(r.path.size()));
        }
        // Inside a renamed folder by its new name: the import would make
        // it where the stick has no such folder yet (#405).
        if (m_staged.count(r.id) > 0 && !title && within(playlist, r.to) && playlist != r.to) {
            return QStringLiteral("\"%1\" is in \"%2\", which is \"%3\" until you Save. Save first, then add "
                                  "to it.")
                .arg(playlist, r.to, r.path);
        }
    }
    // The import makes it where it is missing, as the stick is now: an
    // add looked up beside it would find it only where it is already.
    if (importMakes(playlist)) {
        return QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then add tracks to it.")
            .arg(playlist);
    }
    return partialAdditionsRefusal(playlist);
}

QString PlaylistEditController::partialAdditionsRefusal(const QString &playlist) const
{
    // Staged before it was to be made where missing, they go into the
    // libraries that had it then: made now, the others would have the
    // playlist without them.
    const QStringList names = namesOf(playlist);
    const bool partial = std::any_of(m_additions.begin(), m_additions.end(), [&](const Edit &a) {
        return a.partial && names.contains(a.playlist) && m_staged.count(a.id) > 0;
    });
    if (!partial) {
        return {};
    }
    return QStringLiteral("Tracks wait to be added to \"%1\" in the libraries that have it now only. Save them "
                          "first, then add to it.")
        .arg(playlist);
}

QString PlaylistEditController::whereMissingRefusal(const QString &playlist, const PlaylistWhereabouts &where)
{
    if (!where.several.isEmpty()) {
        return ambiguous(playlist, where.several);
    }
    if (!where.folders.isEmpty()) {
        return QStringLiteral("\"%1\" is a folder in %2, not a playlist, so it takes no tracks. Rename the folder "
                              "first.")
            .arg(playlist, spokenNames(where.folders));
    }
    // An Engine playlist holding others is one Browse adds to as it
    // always has, but whether a player lists the tracks of such a playlist
    // is not known, so it is never made the playlist every library holds
    // (Own Recordings').
    QStringList holding;
    for (const QString &library : where.holdingOthers) {
        if (!where.folders.contains(library)) {
            holding << library;
        }
    }
    if (!holding.isEmpty()) {
        return QStringLiteral("\"%1\" holds other playlists in %2, so it cannot be the playlist of your "
                              "recordings. Move those playlists out of it, or rename it, in Engine DJ first.")
            .arg(playlist, spokenNames(holding));
    }
    if (where.onStick.isEmpty()) {
        return QStringLiteral("This stick has no library to add a playlist to.");
    }
    return {};
}

bool PlaylistEditController::importMakes(const QString &playlist) const
{
    return m_session && m_session->pendingIds().contains(CreatePlaylistChange::importIdFor(playlist.toStdString()));
}

bool PlaylistEditController::addToPlaylistMakingItWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                               const QString &playlist, const QString &filePath,
                                                               const QString &title, int toIndex,
                                                               const QString &moveFrom, const QStringList &moveFromTitles)
{
    return requestAddWhereMissing(rekordboxPath, enginePath, playlist, {{filePath, title, toIndex}}, moveFrom,
                                  moveFromTitles);
}

bool PlaylistEditController::addTracksToPlaylistMakingItWhereMissing(const QString &rekordboxPath,
                                                                     const QString &enginePath, const QString &playlist,
                                                                     const QVariantList &tracks, const QString &moveFrom,
                                                                     const QStringList &moveFromTitles)
{
    return requestAddWhereMissing(rekordboxPath, enginePath, playlist, tracksOf(tracks), moveFrom, moveFromTitles);
}

PlaylistEditController::PlaylistTracks PlaylistEditController::tracksOf(const QVariantList &tracks)
{
    PlaylistTracks found;
    QSet<QString> files;
    for (const QVariant &entry : tracks) {
        const QVariantMap track = entry.toMap();
        const QString file = track.value(QStringLiteral("filePath")).toString();
        // A playlist holds a file once: the first of two counts.
        if (file.isEmpty() || !files.contains(file)) {
            files.insert(file);
            found.push_back({file, track.value(QStringLiteral("title")).toString()});
        }
    }
    return found;
}

std::vector<std::string> PlaylistEditController::filesOf(const PlaylistTracks &tracks)
{
    std::vector<std::string> files;
    files.reserve(tracks.size());
    for (const PlaylistTrack &track : tracks) {
        files.push_back(track.filePath.toStdString());
    }
    return files;
}

std::optional<PlaylistEditController::PlaylistTracks> PlaylistEditController::withoutRefused(
    PlaylistTracks tracks, const QString &done, const std::function<QString(const PlaylistTrack &)> &refusal)
{
    const std::size_t asked = tracks.size();
    QStringList refused;
    std::erase_if(tracks, [&](const PlaylistTrack &track) {
        const QString why = track.filePath.isEmpty()
            ? QStringLiteral("\"%1\" has no file on the stick that Seabass knows of. Take it out of the selection, then "
                             "try again.")
                  .arg(track.title)
            : refusal(track);
        if (why.isEmpty()) {
            return false;
        }
        refused << why;
        return true;
    });
    if (refused.isEmpty()) {
        return tracks;
    }
    if (m_replaying) {
        for (const QString &why : refused) {
            refuseKeptEdit(why);
        }
        return tracks.empty() ? std::nullopt : std::optional<PlaylistTracks>(std::move(tracks));
    }
    QString message = refused.first();
    if (refused.size() > 1) {
        message += QStringLiteral(" %1 more of the tracks cannot be %2 either.").arg(refused.size() - 1).arg(done);
    }
    if (asked > 1) {
        message += QStringLiteral(" So none of the %1 tracks is %2.").arg(asked).arg(done);
    }
    setErrorMessage(message);
    return std::nullopt;
}

QString PlaylistEditController::moveOutRefusal(const QString &moveFrom, const QString &playlist, std::size_t tracks) const
{
    if (moveFrom.isEmpty()) {
        return {};
    }
    if (namesOf(playlist).contains(moveFrom) || namesOf(moveFrom).contains(playlist)) {
        return (tracks == 1
                    ? QStringLiteral("The track is in \"%1\" already, so there is nothing to move. Choose another playlist.")
                    : QStringLiteral("The tracks are in \"%1\" already, so there is nothing to move. Choose another "
                                     "playlist."))
            .arg(playlist);
    }
    if (importMakes(moveFrom)) {
        return QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then take tracks out of it.")
            .arg(moveFrom);
    }
    // One made only where it is missing is on the stick in the others.
    if (isNewPlaylistStaged(moveFrom) && !isMadeWhereMissing(moveFrom)) {
        return (tracks == 1 ? QStringLiteral("\"%1\" is not saved yet. Save first, then move the track.")
                            : QStringLiteral("\"%1\" is not saved yet. Save first, then move the tracks."))
            .arg(moveFrom);
    }
    return {};
}

bool PlaylistEditController::requestAddWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                    const QString &playlist, const PlaylistTracks &asked,
                                                    const QString &moveFromListed, const QStringList &moveFromTitles)
{
    const QString moveFrom = pathListedAs(moveFromListed, moveFromTitles);
    const QString shown = shownForEdit();
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist, moveFrom}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || asked.empty() || (asked.size() == 1 && asked.front().filePath.isEmpty())
        || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const QString done = moveFrom.isEmpty() ? QStringLiteral("added") : QStringLiteral("moved");
    const std::optional<PlaylistTracks> allowed = withoutRefused(asked, done, [&](const PlaylistTrack &track) {
        return trackGoingRefusal(track.filePath, track.title, playlist);
    });
    if (!allowed) {
        return false;
    }
    const PlaylistTracks tracks = *allowed;
    // A move is one step: both playlists are looked up together.
    if (const QString refusal = moveOutRefusal(moveFrom, playlist, tracks.size()); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const bool moving = !moveFrom.isEmpty();
    const std::optional<domain::PlaylistPath> sourcePath =
        moving ? stickTitlesOf(moveFrom, moveFromTitles) : std::nullopt;
    if (const QString refusal = whereMissingRefusal(playlist); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (lastAddPlaylist() != playlist) {
        openSeabassSettings().setValue(QLatin1String(LastAddKey), playlist);
        emit lastAddPlaylistChanged();
    }
    // One lookup for both: the create is staged with the add, never
    // ahead of a lookup that may still refuse it.
    lookUpWithFiles(
        rekordboxPath, enginePath, playlist.toStdString(), moving ? stickPathOf(moveFrom).toStdString() : std::string(),
        filesOf(tracks), [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &source) {
            QString refusal = whereMissingRefusal(playlist);
            if (refusal.isEmpty()) {
                refusal = whereMissingRefusal(playlist, where);
            }
            if (!refusal.isEmpty()) {
                setErrorMessage(refusal);
                return;
            }
            const PlaylistReach reach = trackEditReach(where, std::nullopt);
            if (const QString undecided = trackEditRefusal(playlist, reach); !undecided.isEmpty()) {
                setErrorMessage(undecided);
                return;
            }
            PendingAdd add{rekordboxPath, enginePath, playlist, tracks, moveFrom, where.onStick};
            add.shown = shown;
            add.moveFromTitles = moveFromTitles;
            add.only.path = reach.path;
            if (const QString unknown = where.having.isEmpty() ? QString() : trackEditUnknown(playlist, add.only);
                !unknown.isEmpty()) {
                setErrorMessage(unknown);
                return;
            }
            add.whereMissing = true;
            add.having = where.having;
            if (!isNewPlaylistStaged(playlist)) {
                for (const QString &library : where.onStick) {
                    if (!where.having.contains(library)) {
                        add.createIn << library;
                    }
                }
            }
            // The create goes without titles: Save could not tell a
            // playlist inside a folder from a "/" in a name and would
            // refuse it after its backups (#324), so it is refused here.
            if (!add.createIn.isEmpty() && !createRefusalFor(playlist.toStdString(), {}).empty()) {
                setErrorMessage(QStringLiteral("\"%1\" is not made in %2: Seabass cannot tell a playlist inside a "
                                               "folder from one whose name holds a \"/\". Make it there with "
                                               "rekordbox or Engine DJ first, then add the track again.")
                                    .arg(playlist, spokenNames(add.createIn)));
                return;
            }
            if (!lookedOut(add, sourcePath, source)) {
                return;
            }
            // Every library on the stick has the playlist by the add's
            // turn; those without a row for a file are asked about.
            stageOrAsk(std::move(add), where, {});
        });
    return true;
}

QString PlaylistEditController::lastAddPlaylist() const
{
    return openSeabassSettings().value(QLatin1String(LastAddKey)).toString();
}

bool PlaylistEditController::addToPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                           const QString &filePath, const QString &title, int toIndex,
                                           const QString &moveFrom, const QStringList &titles,
                                           const QStringList &moveFromTitles)
{
    return requestAdd(rekordboxPath, enginePath, playlist, {{filePath, title, toIndex}}, moveFrom, titles, moveFromTitles);
}

bool PlaylistEditController::addTracksToPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                                 const QString &playlist, const QVariantList &tracks,
                                                 const QString &moveFrom, const QStringList &titles,
                                                 const QStringList &moveFromTitles)
{
    return requestAdd(rekordboxPath, enginePath, playlist, tracksOf(tracks), moveFrom, titles, moveFromTitles);
}

bool PlaylistEditController::requestAdd(const QString &rekordboxPath, const QString &enginePath, const QString &listed,
                                        const PlaylistTracks &asked, const QString &moveFromListed,
                                        const QStringList &titles, const QStringList &moveFromTitles)
{
    const QString playlist = pathListedAs(listed, titles);
    const QString moveFrom = pathListedAs(moveFromListed, moveFromTitles);
    const QString shown = shownForEdit();
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist, moveFrom}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || asked.empty() || (asked.size() == 1 && asked.front().filePath.isEmpty())
        || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const QString done = moveFrom.isEmpty() ? QStringLiteral("added") : QStringLiteral("moved");
    const std::optional<PlaylistTracks> allowed = withoutRefused(asked, done, [&](const PlaylistTrack &track) {
        return trackGoingRefusal(track.filePath, track.title, playlist);
    });
    if (!allowed) {
        return false;
    }
    const PlaylistTracks tracks = *allowed;
    // A move is one step: both playlists are looked up together.
    if (const QString refusal = moveOutRefusal(moveFrom, playlist, tracks.size()); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const bool moving = !moveFrom.isEmpty();
    const std::optional<domain::PlaylistPath> sourcePath =
        moving ? stickTitlesOf(moveFrom, moveFromTitles) : std::nullopt;
    // The import makes it where it is missing, as the stick is now: an
    // add looked up beside it would find it only where it is already.
    const auto madeByImport = [=, this]() -> QString {
        return importMakes(playlist)
                   ? QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then add tracks to "
                                    "it.")
                         .arg(playlist)
                   : QString();
    };
    // Into a playlist, or out of one, that is staged to go, or whose
    // folder is: the delete would meet it at Save. Asked again at the
    // lookup.
    const auto going = [=, this]() -> QString {
        QStringList names = namesOf(playlist);
        if (!moveFrom.isEmpty()) {
            names << namesOf(moveFrom);
        }
        return trackEditGoingRefusal(names, QStringLiteral("Adding a track to \"%1\"").arg(playlist));
    };
    if (const QString refusal = madeByImport(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (const QString refusal = going(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (madeAs(playlist, true)) {
        setErrorMessage(QStringLiteral("\"%1\" was made as a folder, and a folder takes only playlists and folders, "
                                       "no tracks. Choose a playlist to add the track to.")
                            .arg(playlist));
        return false;
    }
    // Remembered at once, so the menu offers it again straight away.
    if (lastAddPlaylist() != playlist) {
        openSeabassSettings().setValue(QLatin1String(LastAddKey), playlist);
        emit lastAddPlaylistChanged();
    }
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    // Looked up by the path the stick has now, staged under the name shown
    // (see renamePlaylist); the files' rows in the same worker round.
    lookUpWithFiles(
        rekordboxPath, enginePath, stickPathOf(playlist).toStdString(),
        moving ? stickPathOf(moveFrom).toStdString() : std::string(), filesOf(tracks),
        [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &source) {
            if (const QString refusal = madeByImport(); !refusal.isEmpty()) {
                setErrorMessage(refusal);
                return;
            }
            if (const QString refusal = going(); !refusal.isEmpty()) {
                setErrorMessage(refusal);
                return;
            }
            // Asked when its turn comes: a create queued before it is
            // staged by then. A folder of that name is no playlist: that
            // library is left out, and the page asks first. Unless Engine's
            // playlist there holds tracks of its own (and playlists as
            // well, #361): there the track goes to the folder's "<name>
            // tracks" playlist, which Save makes first in the folder. One
            // holding playlists only is a folder on both sides.
            const bool made = isNewPlaylistStaged(playlist);
            const PlaylistReach reach = made ? PlaylistReach{} : trackEditReach(where, path);
            if (const QString refusal = trackEditRefusal(playlist, reach); !refusal.isEmpty()) {
                setErrorMessage(refusal);
                return;
            }
            const bool engineHolds = where.holdingTracks.contains(QLatin1String("engine"));
            QStringList libraries;
            QStringList folders;
            for (const QString &library : made ? where.onStick : where.having) {
                if (reach.others.contains(library)) {
                    continue;
                }
                (!made && !engineHolds && where.folders.contains(library) ? folders : libraries) << library;
            }
            if (libraries.isEmpty()) {
                setErrorMessage(folders.isEmpty()
                                    ? QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist)
                                    : QStringLiteral("\"%1\" is a folder in %2, not a playlist, so it takes no "
                                                     "tracks.")
                                          .arg(playlist, spokenNames(folders)));
                return;
            }
            if (!where.several.isEmpty()) {
                setErrorMessage(ambiguous(playlist, where.several));
                return;
            }
            PendingAdd add{rekordboxPath, enginePath, playlist, tracks, moveFrom, libraries};
            add.shown = shown;
            add.folders = folders;
            add.madeAtLookup = made;
            add.moveFromTitles = moveFromTitles;
            if (made) {
                // At the top level, so its name is its one title (#324).
                add.only = {domain::PlaylistPath::of({playlist.toStdString()}), {}};
            } else {
                add.only = {titlesAtSave(playlist, titles, reach), reach.others};
                if (const QString unknown = trackEditUnknown(playlist, add.only); !unknown.isEmpty()) {
                    setErrorMessage(unknown);
                    return;
                }
            }
            add.partial = std::any_of(where.onStick.begin(), where.onStick.end(),
                                      [&](const QString &library) { return !libraries.contains(library); });
            // Made by this Save where a library lacked it: the add goes by
            // that rule, and is kept over a restart by it, so it is never
            // made again into the libraries that had it only.
            if (const auto madeWhere = m_madeWhereMissing.find(playlist);
                made && madeWhere != m_madeWhereMissing.end()) {
                add.whereMissing = true;
                add.having = madeWhere->second;
            }
            if (!lookedOut(add, sourcePath, source)) {
                return;
            }
            stageOrAsk(std::move(add), where, folders);
        });
    return true;
}

bool PlaylistEditController::lookedOut(PendingAdd &add, const std::optional<domain::PlaylistPath> &path,
                                       const PlaylistWhereabouts &source)
{
    if (add.moveFrom.isEmpty()) {
        return true;
    }
    add.out = removalFrom(add.moveFrom, add.moveFromTitles, path, source);
    if (add.out) {
        add.out->shown = m_replayOut ? m_replayOut->shown : add.shown;
        return true;
    }
    if (!m_replaying) {
        return false;
    }
    // The playlist a kept move came from is gone, or cannot be told: the
    // adds are still wanted, and without them the tracks would be nowhere.
    for (std::size_t i = 0; i < add.tracks.size(); ++i) {
        m_replayRefusals << m_replayError;
    }
    m_replayError.clear();
    m_replayOut.reset();
    add.moveFrom.clear();
    add.moveFromTitles.clear();
    return true;
}

QStringList PlaylistEditController::leavesIn(const PendingAdd &add, const PlaylistTrack &track)
{
    QStringList libraries;
    for (const QString &library : add.out ? add.out->libraries : QStringList()) {
        if (add.libraries.contains(library) && track.withFile.contains(library)) {
            libraries << library;
        }
    }
    return libraries;
}

QString PlaylistEditController::stayingText(const PendingAdd &add)
{
    if (!add.out) {
        return {};
    }
    // One without a row in a library is in no playlist there, and one that
    // is added nowhere is not moved at all.
    QStringList libraries;
    for (const QString &library : add.out->libraries) {
        if (add.libraries.contains(library)) {
            continue;
        }
        if (std::any_of(add.tracks.begin(), add.tracks.end(), [&](const PlaylistTrack &track) {
                return !track.nowhere && track.withFile.contains(library);
            })) {
            libraries << library;
        }
    }
    if (libraries.isEmpty()) {
        return {};
    }
    // Not that they are in it there: libraries may differ in that.
    return QStringLiteral("In %1 nothing is taken out of \"%2\", because \"%3\" is not there.")
        .arg(spokenNames(libraries), add.moveFrom, add.playlist);
}

QString PlaylistEditController::stayingNote(const QString &playlist, const QString &filePath) const
{
    const auto it = m_waitingAdds.find({playlist, filePath});
    return it == m_waitingAdds.end() ? QString() : stayingText(it->second);
}

void PlaylistEditController::stageOrAsk(PendingAdd add, const PlaylistWhereabouts &where, const QStringList &folders)
{
    // A file the lookup says nothing of has no row in any library.
    const auto rowsOf = [&where](const PlaylistTrack &track) {
        const auto it = where.files.find(track.filePath.toStdString());
        return it == where.files.end() ? PlaylistWhereabouts::FileRows{} : it->second;
    };
    std::optional<PlaylistTracks> allowed =
        withoutRefused(add.tracks, add.moveFrom.isEmpty() ? QStringLiteral("added") : QStringLiteral("moved"),
                       [&](const PlaylistTrack &track) {
                           return rowNotToldRefusal(rowsOf(track), add.libraries, track.title, add.playlist);
                       });
    if (!allowed) {
        return;
    }
    PlaylistTracks ready;
    PlaylistTracks unanswered;
    std::vector<QStringList> lacking;
    for (PlaylistTrack &track : *allowed) {
        const PlaylistWhereabouts::FileRows rows = rowsOf(track);
        QStringList without;
        for (const QString &library : add.libraries) {
            if (!rows.withFile.contains(library)) {
                without << library;
            }
        }
        track.withFile = rows.withFile;
        track.everywhere = without.isEmpty() && folders.isEmpty();
        track.nowhere = without.size() == add.libraries.size();
        if (track.everywhere || track.anyway) {
            ready.push_back(track);
        } else {
            unanswered.push_back(track);
            lacking.push_back(without);
        }
    }
    add.tracks = *allowed;
    if (unanswered.empty()) {
        if (!stageAdd(add)) {
            refuseKept(add.tracks.size());
        }
        return;
    }
    // Asked for together by the page, they wait together. Kept ones were
    // confirmed already: only those that need an answer now wait for one.
    if (m_replaying && !ready.empty()) {
        PendingAdd now = add;
        now.tracks = ready;
        if (!stageAdd(now)) {
            // What refused these would refuse the others after the answer.
            refuseKept(add.tracks.size());
            return;
        }
        add.tracks = unanswered;
    }
    askAbout(add, lacking, folders);
}

bool PlaylistEditController::stageAdd(const PendingAdd &add)
{
    // Asked again now: the page's answer may have come after a delete was
    // staged. One made where missing is asked about its own playlist below
    // (whereMissingRefusal), in its words.
    QStringList names = add.whereMissing ? QStringList() : namesOf(add.playlist);
    if (!add.moveFrom.isEmpty()) {
        names << namesOf(add.moveFrom);
    }
    if (const QString refusal =
            trackEditGoingRefusal(names, QStringLiteral("Adding a track to \"%1\"").arg(add.playlist));
        !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (const QString refusal = moveOutRefusal(add.moveFrom, add.playlist, add.tracks.size()); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    bool made = false;
    if (add.whereMissing) {
        // Asked again now: the page's answer may have come after a delete,
        // a rename or the import's create was staged.
        if (const QString refusal = whereMissingRefusal(add.playlist); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return false;
        }
        // Made first, unless another add has staged it meanwhile.
        if (!add.createIn.isEmpty() && !isNewPlaylistStaged(add.playlist)) {
            if (!stageCreateWhereMissing(add.rekordboxPath, add.enginePath, add.playlist, add.createIn, add.having)) {
                return false;
            }
            made = true;
        }
    } else {
        // Asked again now as well: the libraries were looked up before
        // the page's answer, and the import's create or a create where
        // missing staged since would leave the others without the track.
        if (importMakes(add.playlist)) {
            setErrorMessage(QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then add "
                                           "tracks to it.")
                                .arg(add.playlist));
            return false;
        }
        if (!add.madeAtLookup && isMadeWhereMissing(add.playlist)) {
            setErrorMessage(QStringLiteral("\"%1\" waits to be made by Save in the libraries that lack it now. Add "
                                           "%2 to it again.")
                                .arg(add.playlist, add.tracks.size() == 1
                                                       ? QStringLiteral("\"%1\"").arg(add.tracks.front().title)
                                                       : QStringLiteral("the %1 tracks").arg(add.tracks.size())));
            return false;
        }
    }
    std::vector<StagedTrack> staged;
    for (const PlaylistTrack &track : add.tracks) {
        const std::string file = track.filePath.toStdString();
        const std::optional<int> place = track.toIndex >= 0 ? std::optional<int>(track.toIndex) : std::nullopt;
        const auto remake = [rekordboxPath = add.rekordboxPath, enginePath = add.enginePath, file, title = track.title,
                             libraries = add.libraries, folders = add.folders, only = add.only, place,
                             shown = add.shown](const std::string &named) -> std::unique_ptr<PendingChange> {
            auto change =
                std::make_unique<AddToPlaylistChange>(rekordboxPath, enginePath, named, file, title, libraries, place);
            change->sayLeftAlone(folders);  // said by the save's summary as well
            change->shownIn(shown);
            // One made by this Save may be staged again under another name
            // (renameNewPlaylist): it is at the top level, so that name is
            // its one title.
            change->onlyOf(!only.path || only.path->shown() == named
                               ? only
                               : OnlyPlaylist{domain::PlaylistPath::of({named}), only.others});
            return change;
        };
        QStringList reaches;
        for (const QString &library : add.libraries) {
            if (track.withFile.contains(library)) {
                reaches << library;
            }
        }
        // The add alone: the removal of a move is an edit of its own, which
        // names this playlist (moveTo).
        staged.push_back({true,
                          {AddToPlaylistChange::idFor(add.playlist.toStdString(), file), add.playlist, track.filePath,
                           track.toIndex, 0, remake, add.partial, reaches},
                          {add.whereMissing ? QStringLiteral("add-where-missing") : QStringLiteral("add"), add.playlist,
                           track.filePath, track.title, track.toIndex, QString(), track.anyway,
                           joinedForKeeping(add.only.path), add.shown}});
    }
    std::size_t leaving = 0;
    QStringList notLeaving;
    for (const PlaylistTrack &track : add.out ? add.tracks : PlaylistTracks()) {
        PendingRemoval out = *add.out;
        out.libraries = leavesIn(add, track);
        if (!out.libraries.isEmpty()) {
            staged.push_back(removalOf(add.rekordboxPath, add.enginePath, out, track, add.playlist));
            ++leaving;
            continue;
        }
        PendingAdd one = add;
        one.tracks = {track};
        if (const QString why = stayingText(one); !why.isEmpty()) {
            notLeaving << QStringLiteral("\"%1\" is not taken out of \"%2\". %3").arg(track.title, add.moveFrom, why);
        }
    }
    if (!stageTracks(std::move(staged))) {
        if (made) {
            takeBackUnneededCreate(add.playlist);
        }
        return false;
    }
    sayOthersStay(add.playlist, add.only.others, add.tracks.size());
    if (leaving > 0) {
        sayOthersStay(add.out->playlist, add.out->only.others, leaving);
    }
    if (m_replaying) {
        // Kept removals with no library left to take the track out of.
        m_replayRefusals << notLeaving;
    }
    // Of kept ones too: it may be fewer libraries than when it was staged.
    const bool tell = !add.asked && (!m_replaying || leaving > 0);
    if (const QString stays = tell ? stayingText(add) : QString(); !stays.isEmpty()) {
        emit stagedWithNote(stays);
    }
    return true;
}

PlaylistEditController::StagedTrack PlaylistEditController::removalOf(const QString &rekordboxPath,
                                                                      const QString &enginePath,
                                                                      const PendingRemoval &out,
                                                                      const PlaylistTrack &track,
                                                                      const QString &moveTo) const
{
    const std::string file = track.filePath.toStdString();
    const auto remake = [rekordboxPath, enginePath, file, title = track.title, libraries = out.libraries,
                         only = out.only, shown = out.shown](const std::string &named) -> std::unique_ptr<PendingChange> {
        auto change =
            std::make_unique<RemoveFromPlaylistChange>(rekordboxPath, enginePath, named, file, title, libraries);
        change->onlyOf(only);
        change->shownIn(shown);
        return change;
    };
    return {false,
            {RemoveFromPlaylistChange::idFor(out.playlist.toStdString(), file), out.playlist, track.filePath, -1, 0, remake,
             false, out.libraries},
            {QStringLiteral("remove"), out.playlist, track.filePath, track.title, -1, QString(), false,
             joinedForKeeping(out.only.path), out.shown, moveTo}};
}

std::unique_ptr<PendingChange> PlaylistEditController::changeOf(const Edit &edit, const StagedEditRequest &request,
                                                                const QString &playlist)
{
    std::unique_ptr<PendingChange> change = edit.remake(playlist.toStdString());
    if (auto *out = dynamic_cast<RemoveFromPlaylistChange *>(change.get()); out && !request.moveTo.isEmpty()) {
        out->moveWith(AddToPlaylistChange::idFor(request.moveTo.toStdString(), request.file.toStdString()), request.moveTo);
    }
    return change;
}

bool PlaylistEditController::addedSince(const Edit &removal) const
{
    const QStringList names = namesOf(removal.playlist);
    return std::any_of(m_additions.begin(), m_additions.end(), [&](const Edit &add) {
        return add.sequence > removal.sequence && add.file == removal.file && names.contains(add.playlist)
               && m_staged.count(add.id) > 0;
    });
}

bool PlaylistEditController::stageTracks(std::vector<StagedTrack> tracks)
{
    std::set<QString> ids;
    for (const StagedTrack &track : tracks) {
        ids.insert(track.edit.id);
    }
    // An add staged again goes last. The removals that belong to it go
    // behind it again: before it, a save would leave them alone. One whose
    // track was put back since is not to take it out after all.
    QStringList putBack;
    const std::size_t asked = tracks.size();
    for (std::size_t i = 0; i < asked; ++i) {
        if (!tracks[i].add || m_staged.count(tracks[i].edit.id) == 0) {
            continue;
        }
        const QStringList belonging = movedOutFor(tracks[i].edit.id);
        for (const QString &id : belonging) {
            if (ids.contains(id)) {
                continue;
            }
            const auto out = std::find_if(m_removals.begin(), m_removals.end(), [&id](const Edit &e) { return e.id == id; });
            if (out == m_removals.end()) {
                continue;
            }
            ids.insert(id);
            if (addedSince(*out)) {
                putBack << id;
            } else {
                tracks.push_back({false, *out, m_requests.at(id)});
            }
        }
    }
    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.reserve(tracks.size());
    for (const StagedTrack &track : tracks) {
        changes.push_back(changeOf(track.edit, track.request, track.edit.playlist));
    }
    if (!m_session->stageAll(std::move(changes))) {
        return false;  // the session reported why
    }
    m_session->unstageAll(putBack);
    for (const QString &id : putBack) {
        m_staged.erase(id);
    }
    // Staged again (a place given or changed), each replaces the one
    // before, in the session and here.
    const auto again = [&ids](const Edit &edit) { return ids.contains(edit.id); };
    std::erase_if(m_additions, again);
    std::erase_if(m_removals, again);
    for (StagedTrack &track : tracks) {
        m_staged.insert(track.edit.id);
        record(track.edit.id, std::move(track.request));
        track.edit.sequence = ++m_sequence;
        (track.add ? m_additions : m_removals).push_back(std::move(track.edit));
    }
    ++m_pendingRevision;
    emit pendingChanged();
    return true;
}

void PlaylistEditController::askAbout(const PendingAdd &add, const std::vector<QStringList> &lacking,
                                      const QStringList &folders)
{
    QStringList folderNames;
    for (const QString &library : folders) {
        folderNames << displayNames({library});
    }
    // Some of them lack the track, and the others have every one.
    QStringList missing;
    QStringList reached;
    for (const QString &library : add.libraries) {
        const bool lacks = std::any_of(lacking.begin(), lacking.end(),
                                       [&](const QStringList &without) { return without.contains(library); });
        (lacks ? missing : reached) << displayNames({library});
    }
    if (add.tracks.size() == 1) {
        // One ask, one answer: the same track asked into the same playlist
        // again while the page still has the first ask is not asked twice.
        const PlaylistTrack &track = add.tracks.front();
        const std::pair<QString, QString> key{add.playlist, track.filePath};
        if (m_waitingAdds.count(key) > 0) {
            m_replayNothingNeeded = true;  // a kept add whose ask is already out
            return;
        }
        m_waitingAdds[key] = add;
        m_waitingAdds[key].asked = true;
        emit additionNeedsLibraries(add.playlist, track.filePath, track.title, missing, track.toIndex, reached,
                                    folderNames);
        return;
    }
    // Nor are the same several.
    if (std::any_of(m_waitingBatches.begin(), m_waitingBatches.end(), [&add](const auto &waiting) {
            return waiting.second.playlist == add.playlist && waiting.second.moveFrom == add.moveFrom
                   && filesOf(waiting.second.tracks) == filesOf(add.tracks);
        })) {
        m_replayNothingNeeded = true;
        return;
    }
    const int ask = ++m_lastAsk;
    m_waitingBatches[ask] = add;
    m_waitingBatches[ask].asked = true;
    const auto count = [&add](bool PlaylistTrack::*what) {
        return static_cast<int>(std::count_if(add.tracks.begin(), add.tracks.end(),
                                              [what](const PlaylistTrack &track) { return track.*what; }));
    };
    // With a folder of the playlist's name every track is asked about,
    // also one that no library lacks.
    std::vector<QStringList> lacked = lacking;
    std::erase_if(lacked, [](const QStringList &without) { return without.isEmpty(); });
    const bool alike = std::all_of(lacked.begin(), lacked.end(),
                                   [&](const QStringList &without) { return without == lacked.front(); });
    emit additionsNeedLibraries({{QStringLiteral("ask"), ask},
                                 {QStringLiteral("playlist"), add.playlist},
                                 {QStringLiteral("tracks"), static_cast<int>(add.tracks.size())},
                                 {QStringLiteral("lacking"), static_cast<int>(lacked.size())},
                                 {QStringLiteral("everywhere"), count(&PlaylistTrack::everywhere)},
                                 {QStringLiteral("nowhere"), count(&PlaylistTrack::nowhere)},
                                 {QStringLiteral("missingLibraries"), missing},
                                 {QStringLiteral("addedLibraries"), reached},
                                 {QStringLiteral("folderLibraries"), folderNames},
                                 {QStringLiteral("alike"), alike},
                                 {QStringLiteral("stays"), stayingText(add)}});
}

void PlaylistEditController::answerBatch(int ask, const std::function<bool(const PlaylistTrack &)> &leaveOut)
{
    const auto it = m_waitingBatches.find(ask);
    if (it == m_waitingBatches.end()) {
        return;
    }
    PendingAdd add = std::move(it->second);
    m_waitingBatches.erase(it);
    setErrorMessage({});
    std::erase_if(add.tracks, leaveOut);
    for (PlaylistTrack &track : add.tracks) {
        track.anyway = !track.everywhere;
    }
    if (add.tracks.empty()) {
        takeBackUnneededCreate(add.playlist);
        return;
    }
    if (attachSession(add.rekordboxPath, add.enginePath)) {
        stageAdd(add);
    }
}

void PlaylistEditController::addAllAnyway(int ask)
{
    // One that no library with the playlist has goes nowhere, and is not
    // taken out of the playlist it was to move from either.
    answerBatch(ask, [](const PlaylistTrack &track) { return track.nowhere; });
}

void PlaylistEditController::addOnlyThoseEverywhere(int ask)
{
    answerBatch(ask, [](const PlaylistTrack &track) { return !track.everywhere; });
}

void PlaylistEditController::dropAdditions(int ask)
{
    answerBatch(ask, [](const PlaylistTrack &) { return true; });
}

void PlaylistEditController::dropWaitingAdditions()
{
    if (asksWaiting() == 0) {
        return;
    }
    std::vector<QString> playlists;
    for (const auto &[key, add] : m_waitingAdds) {
        playlists.push_back(add.playlist);
    }
    for (const auto &[ask, add] : m_waitingBatches) {
        playlists.push_back(add.playlist);
    }
    m_waitingAdds.clear();
    m_waitingBatches.clear();
    // A create kept over a restart, staged only for an add that is now
    // not made, goes with it (dropAddition's rule).
    for (const QString &playlist : playlists) {
        takeBackUnneededCreate(playlist);
    }
    emit waitingAdditionsDropped();
}

void PlaylistEditController::addAnyway(const QString &playlist, const QString &filePath)
{
    const auto it = m_waitingAdds.find({playlist, filePath});
    if (it == m_waitingAdds.end()) {
        return;
    }
    PendingAdd add = it->second;
    add.tracks.front().anyway = true;
    m_waitingAdds.erase(it);
    setErrorMessage({});
    if (attachSession(add.rekordboxPath, add.enginePath)) {
        stageAdd(add);
    }
}

void PlaylistEditController::dropAddition(const QString &playlist, const QString &filePath)
{
    m_waitingAdds.erase({playlist, filePath});
    // A create kept over a restart is staged before its add asks again:
    // the add not made, the create goes with it.
    takeBackUnneededCreate(playlist);
}

void PlaylistEditController::keepOutOfPlaylist(const QString &playlist, const QString &filePath)
{
    for (const QString &name : namesOf(playlist)) {
        unstage(AddToPlaylistChange::idFor(name.toStdString(), filePath.toStdString()));
    }
    takeBackUnneededCreate(playlist);
}

void PlaylistEditController::keepTracksOutOfPlaylist(const QString &playlist, const QVariantList &tracks)
{
    const std::size_t moves = takeBackAdds(addsStagedInto(playlist, tracksOf(tracks)));
    if (moves > 0 && !m_replaying) {
        emit movesTakenBack(movesStayText(playlist, moves));
    }
    takeBackUnneededCreate(playlist);
}

std::map<QString, QString> PlaylistEditController::addsStagedInto(const QString &playlist, const PlaylistTracks &tracks) const
{
    std::map<QString, QString> adds;
    for (const QString &name : namesOf(playlist)) {
        for (const PlaylistTrack &track : tracks) {
            const QString id = AddToPlaylistChange::idFor(name.toStdString(), track.filePath.toStdString());
            if (m_staged.count(id) > 0) {
                adds[track.filePath] = id;
            }
        }
    }
    return adds;
}

std::size_t PlaylistEditController::takeBackAdds(const std::map<QString, QString> &adds)
{
    QStringList ids;
    for (const auto &[file, id] : adds) {
        ids << id;
    }
    std::set<QString> moved;
    for (const auto &[id, file] : movedOutForAll(adds)) {
        ids << id;
        moved.insert(file);
    }
    takeBackStaged(ids);
    return moved.size();
}

std::vector<std::pair<QString, QString>> PlaylistEditController::movedOutForAll(const std::map<QString, QString> &adds) const
{
    std::vector<std::pair<QString, QString>> removals;
    for (const auto &[id, request] : m_requests) {
        const auto add = request.moveTo.isEmpty() ? adds.end() : adds.find(request.file);
        if (add != adds.end() && m_staged.count(id) > 0
            && add->second == AddToPlaylistChange::idFor(request.moveTo.toStdString(), request.file.toStdString())) {
            removals.emplace_back(id, request.file);
        }
    }
    return removals;
}

int PlaylistEditController::movesAmong(const QString &playlist, const QVariantList &tracks) const
{
    std::set<QString> moved;
    for (const auto &[id, file] : movedOutForAll(addsStagedInto(playlist, tracksOf(tracks)))) {
        moved.insert(file);
    }
    return static_cast<int>(moved.size());
}

void PlaylistEditController::takeBackStaged(const QStringList &ids)
{
    QStringList staged;
    for (const QString &id : ids) {
        if (m_staged.erase(id) > 0) {
            staged << id;
        }
    }
    if (staged.isEmpty()) {
        return;
    }
    if (m_session) {
        m_session->unstageAll(staged);
    }
    forgetUnstagedNewPlaylists();
    ++m_pendingRevision;
    emit pendingChanged();
}

PlaylistEditController::PlaylistTracks PlaylistEditController::withoutLeaving(const QString &playlist,
                                                                              const PlaylistTracks &tracks) const
{
    // The last removal of each file and its last add, looked up once for
    // all the tracks.
    const QStringList names = namesOf(playlist);
    const auto last = [&](const std::vector<Edit> &edits) {
        std::map<QString, std::uint64_t> sequences;
        for (const Edit &e : edits) {
            if (names.contains(e.playlist) && m_staged.count(e.id) > 0) {
                std::uint64_t &sequence = sequences[e.file];
                sequence = std::max(sequence, e.sequence);
            }
        }
        return sequences;
    };
    const std::map<QString, std::uint64_t> out = last(m_removals);
    PlaylistTracks staying = tracks;
    if (out.empty()) {
        return staying;
    }
    const std::map<QString, std::uint64_t> in = last(m_additions);
    std::erase_if(staying, [&](const PlaylistTrack &track) {
        const auto leaves = out.find(track.filePath);
        const auto again = in.find(track.filePath);
        return leaves != out.end() && (again == in.end() || again->second < leaves->second);
    });
    return staying;
}

bool PlaylistEditController::isMovedInto(const QString &playlist, const QString &filePath) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        const QString id = AddToPlaylistChange::idFor(name.toStdString(), filePath.toStdString());
        return m_staged.count(id) > 0 && !movedOutFor(id).isEmpty();
    });
}

void PlaylistEditController::takeBackUnneededCreate(const QString &playlist)
{
    if (m_madeWhereMissing.count(playlist) == 0 || !isNewPlaylistStaged(playlist) || !editsOfPlaylist(playlist).empty()) {
        return;
    }
    for (const auto &[key, add] : m_waitingAdds) {
        if (key.first == playlist) {
            return;  // an add still asking may yet be made
        }
    }
    for (const auto &[ask, add] : m_waitingBatches) {
        if (add.playlist == playlist) {
            return;
        }
    }
    unstage(CreatePlaylistChange::idFor(playlist.toStdString()));
}

QVariantMap PlaylistEditController::pendingAdditions() const
{
    return filesByPlaylist(m_additions);
}

QVariantMap PlaylistEditController::pendingRemovals() const
{
    return filesByPlaylist(m_removals);
}

QVariantMap PlaylistEditController::filesByPlaylist(const std::vector<Edit> &edits) const
{
    std::map<QString, QStringList> files;
    for (const Edit &e : edits) {
        if (m_staged.count(e.id) > 0) {
            files[e.playlist] << e.file;
        }
    }
    QVariantMap byPlaylist;
    for (const auto &[playlist, some] : files) {
        byPlaylist.insert(playlist, some);
    }
    return byPlaylist;
}

bool PlaylistEditController::reachesShown(const Edit &edit) const
{
    return m_libraryShown.isEmpty() || edit.libraries.contains(m_libraryShown);
}

QVariantMap PlaylistEditController::pendingAddedAgain() const
{
    // When each track was staged out, looked up once for all the adds.
    std::map<std::pair<QString, QString>, std::uint64_t> out;
    for (const Edit &r : m_removals) {
        if (m_staged.count(r.id) > 0 && reachesShown(r)) {
            out[{r.playlist, r.file}] = r.sequence;
        }
    }
    QVariantMap again;
    if (out.empty()) {
        return again;
    }
    for (const Edit &a : m_additions) {
        if (m_staged.count(a.id) == 0 || !reachesShown(a)) {
            continue;
        }
        for (const QString &name : namesOf(a.playlist)) {
            const auto it = out.find({name, a.file});
            if (it != out.end() && it->second < a.sequence) {
                again[a.playlist] = again.value(a.playlist).toStringList() << a.file;
                break;
            }
        }
    }
    return again;
}

int PlaylistEditController::trackCountChange(const QString &playlist) const
{
    const QStringList names = namesOf(playlist);
    int change = 0;
    for (const Edit &a : m_additions) {
        change += names.contains(a.playlist) && m_staged.count(a.id) > 0 ? 1 : 0;
    }
    for (const Edit &r : m_removals) {
        change -= names.contains(r.playlist) && m_staged.count(r.id) > 0 && reachesShown(r) ? 1 : 0;
    }
    return change;
}

bool PlaylistEditController::isPlaylistEdited(const QString &playlist) const
{
    const QStringList names = namesOf(playlist);
    const auto staged = [&](const Edit &c) { return names.contains(c.playlist) && m_staged.count(c.id) > 0; };
    return std::any_of(m_additions.begin(), m_additions.end(), staged)
        || std::any_of(m_removals.begin(), m_removals.end(), staged)
        || std::any_of(m_moves.begin(), m_moves.end(), staged) || isRenameStaged(playlist);
}

bool PlaylistEditController::moveInPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                            const QString &playlist, const QString &filePath, const QString &title,
                                            int toIndex, const QStringList &titles)
{
    return requestMoves(rekordboxPath, enginePath, playlist, {{filePath, title, std::max(toIndex, -1)}}, titles);
}

bool PlaylistEditController::moveTracksInPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                                  const QString &playlist, const QVariantList &tracks,
                                                  const QStringList &titles)
{
    PlaylistTracks moves;
    QStringList inPlace;
    std::set<QString> carried;
    for (const QVariant &entry : tracks) {
        const QVariantMap track = entry.toMap();
        const PlaylistTrack move{track.value(QStringLiteral("filePath")).toString(),
                                 track.value(QStringLiteral("title")).toString(),
                                 track.value(QStringLiteral("toIndex"), -1).toInt()};
        if (track.value(QStringLiteral("carried")).toBool()) {
            carried.insert(move.filePath);
        }
        if (move.toIndex >= 0) {
            moves.push_back(move);
        } else {
            inPlace << move.filePath;
        }
    }
    if (moves.empty()) {
        keepPositionsInPlaylist(playlist, tracks);
        return true;
    }
    return requestMoves(rekordboxPath, enginePath, playlist, moves, titles, inPlace, carried);
}

bool PlaylistEditController::requestMoves(const QString &rekordboxPath, const QString &enginePath, const QString &listed,
                                          const PlaylistTracks &asked, const QStringList &titles,
                                          const QStringList &inPlace, const std::set<QString> &carried)
{
    const QString playlist = pathListedAs(listed, titles);
    const QString shown = shownForEdit();
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || asked.empty() || (asked.size() == 1 && asked.front().filePath.isEmpty())
        || std::any_of(asked.begin(), asked.end(), [](const PlaylistTrack &track) { return track.toIndex < 0; })
        || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    // One carried along was moved before it was to be deleted, and stays
    // where the list shows it until then.
    const std::optional<PlaylistTracks> allowed = withoutRefused(asked, QStringLiteral("moved"), [&](const PlaylistTrack &track) {
        return carried.count(track.filePath) > 0 ? QString() : trackGoingRefusal(track.filePath, track.title, playlist);
    });
    if (!allowed) {
        return false;
    }
    const PlaylistTracks tracks = *allowed;
    // The import's playlist is made by Save: moving in it would meet the
    // import's own order (#547).
    if (importMakes(playlist)) {
        setErrorMessage(QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then move its "
                                       "tracks.")
                            .arg(playlist));
        return false;
    }
    // A playlist staged to go, or whose folder is, is not reordered: the
    // delete would meet the move at Save. Asked again at the lookup.
    const auto going = [=, this]() {
        return trackEditGoingRefusal(namesOf(playlist), QStringLiteral("Moving a track in \"%1\"").arg(playlist));
    };
    if (const QString refusal = going(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const std::string name = playlist.toStdString();
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    lookUp(rekordboxPath, enginePath, stickPathOf(playlist).toStdString(), [=, this](const PlaylistWhereabouts &where) {
        if (const QString refusal = going(); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        // A playlist staged to be created holds only what is staged into
        // it, and is written in every library on the stick.
        const bool made = isNewPlaylistStaged(playlist);
        const PlaylistReach reach = made ? PlaylistReach{} : trackEditReach(where, path);
        if (const QString refusal = trackEditRefusal(playlist, reach); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        const QStringList libraries = made ? where.onStick : reach.libraries;
        if (libraries.isEmpty()) {
            setErrorMessage(QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist));
            return;
        }
        if (!where.several.isEmpty()) {
            setErrorMessage(ambiguous(playlist, where.several));
            return;
        }
        // One made by this Save is at the top level: its name is its one
        // title (#324), also under another name (renameNewPlaylist).
        const OnlyPlaylist only = made ? OnlyPlaylist{domain::PlaylistPath::of({name}), {}}
                                       : OnlyPlaylist{titlesAtSave(playlist, titles, reach), reach.others};
        if (const QString unknown = made ? QString() : trackEditUnknown(playlist, only); !unknown.isEmpty()) {
            setErrorMessage(unknown);
            return;
        }
        std::vector<Edit> edits;
        std::vector<std::unique_ptr<PendingChange>> changes;
        for (const PlaylistTrack &track : tracks) {
            const std::string file = track.filePath.toStdString();
            const auto remake = [=](const std::string &named) -> std::unique_ptr<PendingChange> {
                auto change = std::make_unique<MoveInPlaylistChange>(rekordboxPath, enginePath, named, file, track.title,
                                                                     track.toIndex, libraries);
                change->onlyOf(made ? OnlyPlaylist{domain::PlaylistPath::of({named}), {}} : only);
                change->shownIn(shown);
                return change;
            };
            changes.push_back(remake(name));
            edits.push_back({MoveInPlaylistChange::idFor(name, file), playlist, track.filePath, track.toIndex, 0, remake});
        }
        if (!m_session->stageAll(std::move(changes))) {
            return;
        }
        QStringList dropped;
        const auto dropMove = [&](const QString &file, const QString &spelled) {
            const QString id = MoveInPlaylistChange::idFor(spelled.toStdString(), file.toStdString());
            if (m_staged.erase(id) > 0) {
                dropped << id;
            }
        };
        for (const QString &spelled : namesOf(playlist)) {
            for (const QString &file : inPlace) {
                dropMove(file, spelled);
            }
            // Moved before a rename: under the old name, so not replaced.
            for (const PlaylistTrack &track : tracks) {
                if (spelled != playlist) {
                    dropMove(track.filePath, spelled);
                }
            }
        }
        if (!dropped.isEmpty()) {
            m_session->unstageAll(dropped);
        }
        // The same id: the session replaced the move staged before, and
        // the preview takes this one, last.
        std::set<QString> ids;
        for (const Edit &edit : edits) {
            ids.insert(edit.id);
        }
        std::erase_if(m_moves, [&](const Edit &m) { return ids.contains(m.id); });
        for (std::size_t i = 0; i < edits.size(); ++i) {
            const PlaylistTrack &track = tracks[i];
            m_staged.insert(edits[i].id);
            record(edits[i].id, {QStringLiteral("move"), playlist, track.filePath, track.title, track.toIndex, QString(), false,
                                 joinedForKeeping(only.path), shown});
            edits[i].sequence = ++m_sequence;
            m_moves.push_back(std::move(edits[i]));
        }
        ++m_pendingRevision;
        emit pendingChanged();
        sayOthersStay(playlist, only.others, tracks.size());
    });
    return true;
}

void PlaylistEditController::keepPositionInPlaylist(const QString &playlist, const QString &filePath)
{
    for (const QString &name : namesOf(playlist)) {
        unstage(MoveInPlaylistChange::idFor(name.toStdString(), filePath.toStdString()));
    }
}

void PlaylistEditController::keepPositionsInPlaylist(const QString &playlist, const QVariantList &tracks)
{
    const PlaylistTracks kept = tracksOf(tracks);
    QStringList ids;
    for (const QString &name : namesOf(playlist)) {
        for (const PlaylistTrack &track : kept) {
            ids << MoveInPlaylistChange::idFor(name.toStdString(), track.filePath.toStdString());
        }
    }
    takeBackStaged(ids);
}

bool PlaylistEditController::isMoveStaged(const QString &playlist, const QString &filePath) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        return m_staged.count(MoveInPlaylistChange::idFor(name.toStdString(), filePath.toStdString())) > 0;
    });
}

QVariantMap PlaylistEditController::pendingMoves() const
{
    // The moves, and the places of the tracks added at one, in the order
    // they were staged: Save puts an added track at its place as it adds
    // it, among the moves before and after it. A place is flagged
    // "addedAt", so the list shows the row as added, not moved.
    std::vector<const Edit *> edits;
    for (const Edit &m : m_moves) {
        if (m_staged.count(m.id) > 0) {
            edits.push_back(&m);
        }
    }
    for (const Edit &a : m_additions) {
        if (m_staged.count(a.id) > 0 && a.toIndex >= 0) {
            edits.push_back(&a);
        }
    }
    // Any other add after one of these goes to the end when its turn comes:
    // the places staged before it are counted without it, or, taken out and
    // added again, where it was.
    std::map<QString, std::uint64_t> firstPlace;
    for (const Edit *e : edits) {
        const auto first = firstPlace.try_emplace(e->playlist, e->sequence).first;
        first->second = std::min(first->second, e->sequence);
    }
    for (const Edit &a : m_additions) {
        if (firstPlace.empty() || m_staged.count(a.id) == 0 || a.toIndex >= 0) {
            continue;
        }
        for (const QString &name : namesOf(a.playlist)) {
            if (const auto first = firstPlace.find(name); first != firstPlace.end() && first->second < a.sequence) {
                edits.push_back(&a);
                break;
            }
        }
    }
    std::sort(edits.begin(), edits.end(), [](const Edit *a, const Edit *b) { return a->sequence < b->sequence; });
    QVariantMap moves;
    for (const Edit *e : edits) {
        QVariantList list = moves.value(e->playlist).toList();
        QVariantMap entry{{QStringLiteral("filePath"), e->file}, {QStringLiteral("toIndex"), e->toIndex}};
        if (e->id.startsWith(QStringLiteral("addcue:add-to-playlist:"))) {
            entry.insert(QStringLiteral("addedAt"), true);
        }
        list << entry;
        moves[e->playlist] = list;
    }
    return moves;
}

bool PlaylistEditController::isAdditionStaged(const QString &playlist, const QString &filePath) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        return m_staged.count(AddToPlaylistChange::idFor(name.toStdString(), filePath.toStdString())) > 0;
    });
}

void PlaylistEditController::dropNewPlaylist(const QString &name)
{
    // The tracks staged into it go with it, and their moves: without the
    // playlist there is nothing to add them to.
    for (const QString &id : editsOfPlaylist(name)) {
        unstage(id);
    }
    unstage(CreatePlaylistChange::idFor(name.toStdString()));
}

bool PlaylistEditController::isNewPlaylistStaged(const QString &name) const
{
    return m_staged.count(CreatePlaylistChange::idFor(name.toStdString())) > 0;
}

bool PlaylistEditController::isMadeWhereMissing(const QString &name) const
{
    const auto made = m_madeWhereMissing.find(name);
    return made != m_madeWhereMissing.end() && !made->second.isEmpty() && isNewPlaylistStaged(name);
}

void PlaylistEditController::forgetUnstagedNewPlaylists()
{
    m_newPlaylists.removeIf([this](const QString &name) { return !isNewPlaylistStaged(name); });
    std::erase_if(m_madeWhereMissing, [this](const auto &made) { return !isNewPlaylistStaged(made.first); });
    std::erase_if(m_creates, [this](const auto &c) { return !isNewPlaylistStaged(c.first); });
    std::erase_if(m_additions, [this](const Edit &a) { return m_staged.count(a.id) == 0; });
    std::erase_if(m_removals, [this](const Edit &r) { return m_staged.count(r.id) == 0; });
    std::erase_if(m_moves, [this](const Edit &m) { return m_staged.count(m.id) == 0; });
    std::erase_if(m_renames, [this](const Rename &r) { return m_staged.count(r.id) == 0; });
    std::erase_if(m_trackDeletes, [this](const auto &d) { return m_staged.count(d.first) == 0; });
    for (auto &[folder, ids] : m_folderDeletes) {
        std::erase_if(ids, [this](const QString &id) { return m_staged.count(id) == 0; });
    }
    std::erase_if(m_folderDeletes, [](const auto &group) { return group.second.empty(); });
}

bool PlaylistEditController::deletePlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &listed,
                                            const QStringList &titles)
{
    const QString playlist = pathListedAs(listed, titles);
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (const QString conflict = treeNameConflict(namesOf(playlist)); !conflict.isEmpty()) {
        setErrorMessage(conflict);
        return false;
    }
    const std::string name = playlist.toStdString();
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    lookUp(rekordboxPath, enginePath, stickPathOf(playlist).toStdString(), [=, this](const PlaylistWhereabouts &where) {
        if (const QString conflict = treeNameConflict(namesOf(playlist)); !conflict.isEmpty()) {
            setErrorMessage(conflict);
            return;
        }
        // The import's playlist is on no library yet: it says why it waits,
        // not that none has it (#547).
        if (where.having.isEmpty() && importMakes(playlist)) {
            setErrorMessage(QStringLiteral("\"%1\" waits to be made by Save in the libraries that lack it. Save "
                                           "first, then delete it.")
                                .arg(playlist));
            return;
        }
        if (where.having.isEmpty()) {
            setErrorMessage(QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist));
            return;
        }
        if (!where.several.isEmpty()) {
            setErrorMessage(ambiguous(playlist, where.several));
            return;
        }
        // Made by this Save where a library lacks it (a track dragged onto
        // Own Recordings, or the import into it): the delete would reach
        // the libraries that have it now, and the create leave it in the
        // others.
        if (isNewPlaylistStaged(playlist) || importMakes(playlist)) {
            setErrorMessage(QStringLiteral("\"%1\" waits to be made by Save in the libraries that lack it. Save "
                                           "first, then delete it.")
                                .arg(playlist));
            return;
        }
        const DeleteReach reach = deleteReach(where, path);
        if (const QString refusal = deleteRefusal(playlist, reach); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        const auto only = titlesAtSave(playlist, titles, reach);
        if (!only) {
            setErrorMessage(titlesUnknown(playlist));
            return;
        }
        auto change = std::make_unique<DeletePlaylistChange>(rekordboxPath, enginePath, name, reach.libraries);
        change->onlyOf(only);
        change->sayLeftAlone(reach.folders, reach.holding, reach.others);  // said by the save's summary as well
        if (!m_session->stage(std::move(change))) {
            return;  // the session reported why (another page's edits)
        }
        // The playlist alone, whatever was asked of its tracks before.
        if (const QString tracksId = DeleteTracksChange::idForPlaylist(name); m_staged.erase(tracksId) > 0) {
            m_session->unstage(tracksId);
            m_trackDeletes.erase(tracksId);
        }
        m_staged.insert(DeletePlaylistChange::idFor(name));
        record(DeletePlaylistChange::idFor(name), {QStringLiteral("delete"), playlist, QString(), keptTitles(playlist, titles, reach)});
        const QString movesStay = takeBackMovesInto(playlist);
        ++m_pendingRevision;
        emit pendingChanged();
        if (!reach.why.isEmpty()) {
            const QString said = QStringLiteral("\"%1\" is deleted from %2 when you Save. %3")
                                     .arg(playlist, spokenNames(reach.libraries), reach.why);
            notify(movesStay.isEmpty() ? said : said + QLatin1Char(' ') + movesStay);
        } else if (!movesStay.isEmpty() && !m_replaying) {
            emit movesTakenBack(movesStay);
        }
    });
    return true;
}

QString PlaylistEditController::madeBySaveRefusal(const QString &playlist) const
{
    // Made by this Save where a library lacks it (a track dragged onto
    // Own Recordings, or the import into it): a delete would reach the
    // libraries that have it now, and the create leave it in the others.
    if (isNewPlaylistStaged(playlist) || importMakes(playlist)) {
        return QStringLiteral("\"%1\" waits to be made by Save in the libraries that lack it. Save first, then "
                              "delete it.")
            .arg(playlist);
    }
    return {};
}

bool PlaylistEditController::tracksDeletable(const QString &playlist, const PlaylistWhereabouts &where,
                                             const std::optional<domain::PlaylistPath> &path)
{
    if (where.having.isEmpty()) {
        setErrorMessage(QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist));
        return false;
    }
    if (!where.several.isEmpty()) {
        setErrorMessage(ambiguous(playlist, where.several));
        return false;
    }
    // Which files another playlist still uses is a question about every
    // library on the stick: with one of them unread, no file may go.
    if (!where.tracks || !where.tracks->error.isEmpty()) {
        setErrorMessage(QStringLiteral("Could not read the stick's libraries, so no track of \"%1\" is deleted: %2")
                            .arg(playlist, where.tracks ? where.tracks->error : QStringLiteral("nothing was read")));
        return false;
    }
    if (!where.tracks->unreadable.isEmpty()) {
        setErrorMessage(QStringLiteral("%1 on this stick could not be read, so Seabass cannot tell which tracks of \"%2\" "
                                       "another playlist there still uses. No track is deleted.")
                            .arg(displayNames(where.tracks->unreadable), playlist));
        return false;
    }
    // Asked again now: a create of it may have been staged meanwhile.
    if (const QString refusal = madeBySaveRefusal(playlist); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    // As the plain delete: nothing but folders, or Engine's playlist
    // holding others, of that name is nothing to delete.
    if (const QString refusal = deleteRefusal(playlist, deleteReach(where, path)); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    return true;
}

bool PlaylistEditController::planDeleteWithTracks(const QString &rekordboxPath, const QString &enginePath,
                                                  const QString &listed, const QStringList &titles)
{
    const QString playlist = pathListedAs(listed, titles);
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (const QString refusal = madeBySaveRefusal(playlist); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (const QString conflict = treeNameConflict(namesOf(playlist)); !conflict.isEmpty()) {
        setErrorMessage(conflict);
        return false;
    }
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    lookUpWithTracks(rekordboxPath, enginePath, stickPathOf(playlist).toStdString(), path, [=, this](const PlaylistWhereabouts &where) {
        if (!tracksDeletable(playlist, where, path)) {
            return;
        }
        const DeleteReach reach = deleteReach(where, path);
        const domain::PlaylistTracksDeletion &plan = where.tracks->plan;
        // Each file's size once, whichever library knows it.
        std::uint64_t bytes = 0;
        for (const auto &track : plan.going) {
            std::uint64_t size = 0;
            for (const auto &row : track.rows) {
                size = std::max(size, row.fileSizeBytes);
            }
            bytes += size;
        }
        QVariantMap said;
        said["playlist"] = playlist;
        // Handed back with the answer: which playlist was asked about.
        said["titles"] = titles;
        said["libraries"] = displayNames(reach.libraries).split(QStringLiteral(", "));
        // The libraries left alone, in words, for the question to say.
        said["leftAlone"] = reach.why;
        said["going"] = static_cast<int>(plan.going.size());
        // Handed back with the answer: which tracks were agreed to.
        said["files"] = filesGoing(plan, mountPointFor(rekordboxPath, enginePath));
        said["staying"] = static_cast<int>(plan.staying.size());
        said["unsure"] = static_cast<int>(plan.unsure.size());
        said["twoFiles"] = static_cast<int>(std::count_if(plan.unsure.begin(), plan.unsure.end(),
                                                          [](const domain::TrackInNoPlaylist &track) { return track.twoFiles; }));
        said["cannotOpen"] = static_cast<int>(std::count_if(plan.unsure.begin(), plan.unsure.end(),
                                                            [](const domain::TrackInNoPlaylist &track) { return track.cannotOpen; }));
        said["withoutFile"] = plan.withoutFile;
        said["engineUnread"] = engineUnreadText(where.tracks->enginePlaylistsUnread,
                                                QStringLiteral("tracks that another playlist of Engine DJ's holds may be "
                                                               "counted here as going"),
                                                QStringLiteral("Save looks again, and deletes nothing while they cannot be read."));
        said["megabytes"] = static_cast<int>((bytes + 1024 * 1024 - 1) / (1024 * 1024));
        emit deleteWithTracksPlanned(said);
    });
    return true;
}

bool PlaylistEditController::deletePlaylistWithTracks(const QString &rekordboxPath, const QString &enginePath,
                                                      const QString &listed, int confirmedTracks,
                                                      const QStringList &titles, const QStringList &agreedFiles)
{
    const QString playlist = pathListedAs(listed, titles);
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (const QString refusal = madeBySaveRefusal(playlist); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (const QString conflict = treeNameConflict(namesOf(playlist)); !conflict.isEmpty()) {
        setErrorMessage(conflict);
        return false;
    }
    const std::string name = playlist.toStdString();
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    lookUpWithTracks(rekordboxPath, enginePath, stickPathOf(playlist).toStdString(), path, [=, this](const PlaylistWhereabouts &where) {
        if (const QString conflict = treeNameConflict(namesOf(playlist)); !conflict.isEmpty()) {
            setErrorMessage(conflict);
            return;
        }
        if (!tracksDeletable(playlist, where, path)) {
            return;
        }
        const DeleteReach reach = deleteReach(where, path);
        // What was agreed to is these tracks. The stick is read again
        // here (and again when a kept batch is staged after a crash):
        // another one among them, or more, and it is asked again instead.
        const QString mountPoint = mountPointFor(rekordboxPath, enginePath);
        if (!agreedFiles.isEmpty()) {
            if (const QString refusal = notAgreedTo(playlist, where.tracks->plan, mountPoint, agreedFiles);
                !refusal.isEmpty()) {
                setErrorMessage(refusal);
                return;
            }
        }
        const int going = static_cast<int>(where.tracks->plan.going.size());
        if (confirmedTracks >= 0 && going > confirmedTracks) {
            setErrorMessage(QStringLiteral("\"%1\" would take %2 tracks with it now, more than the %3 you agreed to: the "
                                           "stick has changed since. Nothing is staged; ask again to see what would go.")
                                .arg(playlist).arg(going).arg(confirmedTracks));
            return;
        }
        // The playlist first: by the tracks' turn at Save it is gone, and
        // only then is a track of it in no playlist.
        const QString deleteId = DeletePlaylistChange::idFor(name);
        const QString tracksId = DeleteTracksChange::idForPlaylist(name);
        const auto only = titlesAtSave(playlist, titles, reach);
        if (!only) {
            setErrorMessage(titlesUnknown(playlist));
            return;
        }
        auto change = std::make_unique<DeletePlaylistChange>(rekordboxPath, enginePath, name, reach.libraries);
        change->onlyOf(only);
        change->sayLeftAlone(reach.folders, reach.holding, reach.others);  // said by the save's summary as well
        if (!m_session->stage(std::move(change))) {
            return;  // the session reported why (another page's edits)
        }
        // Staged again (a kept batch, or asked twice): the tracks take
        // their place behind the playlist's delete once more.
        if (m_staged.erase(tracksId) > 0) {
            m_session->unstage(tracksId);
        }
        m_trackDeletes.erase(tracksId);
        std::vector<DeleteTracksChange::Entry> entries = entriesOf(where.tracks->plan, where.onStick);
        if (!entries.empty()) {
            FilesGoing files;
            for (const auto &entry : entries) {
                files.emplace(application::normalizedPathKey(entry.filePath), entry.otherFiles);
            }
            if (!m_session->stage(DeleteTracksChange::forPlaylist(rekordboxPath, enginePath, name, std::move(entries)))) {
                // Not half of what was asked: the playlist alone is not it.
                m_session->unstage(deleteId);
                m_staged.erase(deleteId);
                ++m_pendingRevision;
                emit pendingChanged();
                return;
            }
            m_staged.insert(tracksId);
            m_trackDeletes[tracksId] = std::move(files);
        }
        m_staged.insert(deleteId);
        // One request for the two changes, kept under the playlist's
        // delete: asked again after a crash, it stages both.
        // toIndex carries the number of tracks agreed to, title the
        // playlist's titles and titles the tracks' files.
        StagedEditRequest request{QStringLiteral("deleteWithTracks"), playlist, QString(), keptTitles(playlist, titles, reach), going};
        request.titles = filesGoing(where.tracks->plan, mountPoint).join(FolderEntriesSeparator);
        record(deleteId, std::move(request));
        const QString movesStay = takeBackMovesInto(playlist);
        ++m_pendingRevision;
        emit pendingChanged();
        if (!reach.why.isEmpty()) {
            const QString said = QStringLiteral("\"%1\" is deleted from %2 when you Save. %3")
                                     .arg(playlist, spokenNames(reach.libraries), reach.why);
            notify(movesStay.isEmpty() ? said : said + QLatin1Char(' ') + movesStay);
        } else if (!movesStay.isEmpty() && !m_replaying) {
            emit movesTakenBack(movesStay);
        }
    });
    return true;
}

bool PlaylistEditController::isTracksDeleteStaged(const QString &playlist) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        return m_staged.count(DeleteTracksChange::idForPlaylist(name.toStdString())) > 0;
    });
}

bool PlaylistEditController::isAmong(const FilesGoing &files, const std::string &key, const std::string &filePath)
{
    const auto [first, last] = files.equal_range(key);
    return std::any_of(first, last, [&](const auto &file) {
        return std::none_of(file.second.begin(), file.second.end(), [&](const std::string &other) {
            return infrastructure::paths::spelledAlike(other, filePath);
        });
    });
}

bool PlaylistEditController::isTrackDeleteStaged(const QString &filePath) const
{
    if (m_trackDeletes.empty() || filePath.isEmpty()) {
        return false;
    }
    if (isTrackChosenForDelete(filePath)) {
        return true;
    }
    const std::string file = filePath.toStdString();
    const std::string key = application::normalizedPathKey(file);
    const auto going = std::find_if(m_trackDeletes.begin(), m_trackDeletes.end(), [&](const auto &staged) {
        return m_staged.count(staged.first) > 0 && isAmong(staged.second, key, file);
    });
    if (going == m_trackDeletes.end()) {
        return false;
    }
    // One put into another playlist in this batch stays: the tracks'
    // delete is written last, and leaves alone what a playlist holds by
    // then.
    // Not an add into a playlist that is itself staged to go, or lies in
    // a folder that is: that add finds no playlist at Save.
    return std::none_of(m_additions.begin(), m_additions.end(), [&](const Edit &add) {
        return m_staged.count(add.id) > 0 && application::normalizedPathKey(add.file.toStdString()) == key
               && isAmong(going->second, key, add.file.toStdString()) && !playlistGoes(add.playlist);
    });
}

bool PlaylistEditController::playlistGoes(const QString &playlist) const
{
    const QString deletePrefix = DeletePlaylistChange::idFor(std::string());
    return std::any_of(m_staged.begin(), m_staged.end(), [&](const QString &id) {
        return id.startsWith(deletePrefix) && within(playlist, id.mid(deletePrefix.size()));
    });
}

QString PlaylistEditController::trackDeleteIdOf(const QString &filePath) const
{
    if (m_trackDeletes.empty() || filePath.isEmpty()) {
        return {};
    }
    const std::string file = filePath.toStdString();
    const std::string key = application::normalizedPathKey(file);
    // Two files under one key have an id each, which begins with this one.
    const QString prefix = DeleteTracksChange::idForTrack(file);
    const auto found = std::find_if(m_trackDeletes.begin(), m_trackDeletes.end(), [&](const auto &staged) {
        return staged.first.startsWith(prefix) && m_staged.count(staged.first) > 0 && isAmong(staged.second, key, file);
    });
    return found == m_trackDeletes.end() ? QString() : found->first;
}

bool PlaylistEditController::isTrackChosenForDelete(const QString &filePath) const
{
    return !trackDeleteIdOf(filePath).isEmpty();
}

void PlaylistEditController::keepTrack(const QString &filePath)
{
    if (const QString id = trackDeleteIdOf(filePath); !id.isEmpty()) {
        unstage(id);
    }
}

void PlaylistEditController::keepTracks(const QVariantList &tracks)
{
    QStringList ids;
    for (const PlaylistTrack &track : tracksOf(tracks)) {
        if (const QString id = trackDeleteIdOf(track.filePath); !id.isEmpty()) {
            ids << id;
        }
    }
    takeBackStaged(ids);
}

QString PlaylistEditController::trackGoingRefusal(const QString &filePath, const QString &title,
                                                  const QString &playlist) const
{
    return isTrackChosenForDelete(filePath)
               ? QStringLiteral("\"%1\" is to be deleted from the stick when you Save, so nothing of it changes in \"%2\". "
                                "Keep the track first (its menu, Keep on Stick), then try again.")
                     .arg(title, playlist)
               : QString();
}

QString PlaylistEditController::trackDeleteBlocked(const QString &filePath, const QString &title) const
{
    if (isTrackChosenForDelete(filePath)) {
        return QStringLiteral("\"%1\" is to be deleted from the stick already: Save does it.").arg(title);
    }
    if (isTrackDeleteStaged(filePath)) {
        return QStringLiteral("\"%1\" goes with its playlist already, which is to be deleted with its tracks when you "
                              "Save.")
            .arg(title);
    }
    return {};
}

bool PlaylistEditController::lookUpTrackDelete(const QString &rekordboxPath, const QString &enginePath,
                                               const QString &filePath, const QString &title,
                                               std::function<void(const TrackDeletePlan &)> then)
{
    setErrorMessage({});
    if (filePath.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    if (const QString refusal = trackDeleteBlocked(filePath, title); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUpTrackDeletes(rekordboxPath, enginePath, {{filePath, title}},
                       [=, this, then = std::move(then)](const std::vector<TrackDeletePlan> &plans) {
                           const TrackDeletePlan &plan = plans.front();
                           // Asked again: more may be staged by now.
                           if (const QString refusal = trackDeleteBlocked(filePath, title); !refusal.isEmpty()) {
                               setErrorMessage(refusal);
                               return;
                           }
                           if (const QString refusal = trackDeleteRefusal(plan, title); !refusal.isEmpty()) {
                               setErrorMessage(refusal, trackDeleteUnsure(plan));
                               return;
                           }
                           then(plan);
                       });
    return true;
}

void PlaylistEditController::lookUpTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                                                const PlaylistTracks &tracks,
                                                std::function<void(const std::vector<TrackDeletePlan> &)> then)
{
    Lookup lookup{rekordboxPath, enginePath, std::string(), std::string(), {},
                  [then = std::move(then)](const PlaylistWhereabouts &where, const PlaylistWhereabouts &) {
                      then(*where.trackDeletes);
                  }};
    for (const PlaylistTrack &track : tracks) {
        lookup.tracksToDelete << track.filePath;
    }
    m_lookups.push_back(std::move(lookup));
    runNextLookup();
}

QString PlaylistEditController::trackDeleteLibraryName(const QString &library)
{
    // The format's name, not the program's: the question also says what
    // rekordbox's next export does.
    return library == QLatin1String("rekordbox") ? QStringLiteral("DeviceLibrary") : displayNames({library});
}

PlaylistEditController::AddsByKey PlaylistEditController::stagedAddsByKey() const
{
    AddsByKey adds;
    for (const Edit &add : m_additions) {
        if (m_staged.count(add.id) > 0) {
            adds.emplace(application::normalizedPathKey(add.file.toStdString()), &add);
        }
    }
    return adds;
}

bool PlaylistEditController::anyStays(const std::vector<std::string> &files,
                                      const std::function<bool(const std::string &)> &goes)
{
    return std::any_of(files.begin(), files.end(), [&](const std::string &file) { return !goes(file); });
}

bool PlaylistEditController::preparesDeleteQuestion() const
{
    return std::any_of(m_lookups.begin(), m_lookups.end(), [](const Lookup &lookup) { return lookup.asksToDelete; });
}

PlaylistEditController::PlaylistsLeft PlaylistEditController::playlistsLeft(const TrackDeletePlan &plan,
                                                                            const QString &filePath,
                                                                            const AddsByKey &adds) const
{
    // Save names what the stick has; the page what the list shows: by the
    // new name of a rename, without the playlists the batch takes it out of
    // anyway, with the ones it puts it into.
    PlaylistsLeft left;
    for (const std::string &playlist : plan.playlists) {
        const QString onStick = QString::fromStdString(playlist);
        left.named << onStick;
        QString listed = onStick;
        for (const Rename &r : m_renames) {
            if (m_staged.count(r.id) > 0 && (onStick == r.path || r.inside.contains(onStick))) {
                listed = r.to + onStick.mid(r.path.size());
            }
        }
        if (!playlistGoes(listed) && !playlistGoes(onStick) && !isRemovalStaged(listed, filePath)) {
            left.shown << listed;
        }
    }
    const std::string key = application::normalizedPathKey(filePath.toStdString());
    const FilesGoing file{{key, plan.entry.otherFiles}};
    const auto [first, last] = adds.equal_range(key);
    for (auto it = first; it != last; ++it) {
        const Edit &add = *it->second;
        if (isAmong(file, key, add.file.toStdString()) && !playlistGoes(add.playlist)
            && !left.shown.contains(add.playlist)) {
            left.shown << add.playlist;
        }
    }
    return left;
}

bool PlaylistEditController::planDeleteTrack(const QString &rekordboxPath, const QString &enginePath,
                                             const QString &filePath, const QString &title)
{
    if (preparesDeleteQuestion()) {
        return false;
    }
    const bool asked = lookUpTrackDelete(rekordboxPath, enginePath, filePath, title, [=, this](const TrackDeletePlan &plan) {
        const PlaylistsLeft left = playlistsLeft(plan, filePath, stagedAddsByKey());
        QStringList libraries;
        for (const QString &library : plan.having) {
            libraries << trackDeleteLibraryName(library);
        }
        emit deleteTrackPlanned({{QStringLiteral("filePath"), filePath},
                                 {QStringLiteral("title"), title},
                                 {QStringLiteral("libraries"), libraries},
                                 {QStringLiteral("playlists"), left.shown},
                                 {QStringLiteral("named"), left.named},
                                 {QStringLiteral("engineUnread"), engineUnreadForTracks(plan.enginePlaylistsUnread)},
                                 // Beside which Free Up Space keeps the file.
                                 {QStringLiteral("twin"),
                                  anyStays(plan.entry.otherFiles,
                                           [this](const std::string &other) {
                                               return isTrackChosenForDelete(QString::fromStdString(other));
                                           })},
                                 {QStringLiteral("megabytes"), static_cast<int>((plan.bytes + 1024 * 1024 - 1) / (1024 * 1024))}});
    });
    if (asked) {
        m_lookups.back().asksToDelete = true;
    }
    return asked;
}

bool PlaylistEditController::planDeleteTracks(const QString &rekordboxPath, const QString &enginePath,
                                              const QVariantList &tracks, const QVariantMap &asked)
{
    if (preparesDeleteQuestion()) {
        return false;
    }
    setErrorMessage({});
    PlaylistTracks files = tracksOf(tracks);
    std::erase_if(files, [](const PlaylistTrack &track) { return track.filePath.isEmpty(); });
    if (files.empty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    lookUpTrackDeletes(rekordboxPath, enginePath, files, [=, this](const std::vector<TrackDeletePlan> &plans) {
        QVariantList going;
        QVariantList leftOut;
        QStringList libraries;
        QStringList playlists;
        QSet<QString> playlistsSeen;
        std::set<QString> ids;
        std::uint64_t bytes = 0;
        int sizesUnknown = 0;
        std::vector<const DeleteTracksChange::Entry *> withTwins;
        std::set<std::string> goingFiles;  // in every spelling a library has
        int doubles = 0;
        const AddsByKey adds = stagedAddsByKey();
        for (std::size_t i = 0; i < files.size(); ++i) {
            const PlaylistTrack &track = files[i];
            const TrackDeletePlan &plan = plans[i];
            const QString why = isTrackChosenForDelete(track.filePath) ? QStringLiteral("to be deleted already")
                : isTrackDeleteStaged(track.filePath)                  ? QStringLiteral("goes with its playlist already")
                                                                       : trackDeleteReason(plan);
            if (!why.isEmpty()) {
                leftOut << QVariantMap{{QStringLiteral("title"), track.title}, {QStringLiteral("why"), why}};
                continue;
            }
            // Two spellings of one file are one delete.
            if (!ids.insert(DeleteTracksChange::idForTrack(plan.entry.filePath, !plan.entry.otherFiles.empty())).second) {
                ++doubles;
                continue;
            }
            const PlaylistsLeft left = playlistsLeft(plan, track.filePath, adds);
            going << QVariantMap{{QStringLiteral("filePath"), track.filePath},
                                 {QStringLiteral("title"), track.title},
                                 {QStringLiteral("named"), left.named}};
            for (const QString &playlist : left.shown) {
                if (!playlistsSeen.contains(playlist)) {
                    playlistsSeen.insert(playlist);
                    playlists << playlist;
                }
            }
            for (const QString &library : plan.having) {
                if (const QString name = trackDeleteLibraryName(library); !libraries.contains(name)) {
                    libraries << name;
                }
            }
            bytes += plan.bytes;
            sizesUnknown += plan.bytes == 0 ? 1 : 0;
            goingFiles.insert(plan.entry.filePath);
            for (const domain::Track &row : plan.entry.rows) {
                goingFiles.insert(row.filePath);
            }
            if (!plan.entry.otherFiles.empty()) {
                withTwins.push_back(&plan.entry);
            }
        }
        const auto twins = std::count_if(withTwins.begin(), withTwins.end(), [&](const DeleteTracksChange::Entry *entry) {
            return anyStays(entry->otherFiles, [&](const std::string &other) {
                return goingFiles.count(other) > 0 || isTrackChosenForDelete(QString::fromStdString(other));
            });
        });
        // None goes, or a library cannot be read and so none may: said as an
        // error, with what to do.
        if (going.isEmpty()) {
            withoutRefused(files, QStringLiteral("deleted"), [&](const PlaylistTrack &track) {
                const QString blocked = trackDeleteBlocked(track.filePath, track.title);
                const auto at = std::find_if(files.begin(), files.end(),
                                             [&](const PlaylistTrack &file) { return file.filePath == track.filePath; });
                return blocked.isEmpty() ? trackDeleteRefusal(plans[at - files.begin()], track.title) : blocked;
            });
            return;
        }
        emit deleteTracksPlanned({{QStringLiteral("asked"), asked},
                                  {QStringLiteral("tracks"), going},
                                  {QStringLiteral("leftOut"), leftOut},
                                  {QStringLiteral("libraries"), libraries},
                                  {QStringLiteral("playlists"), playlists},
                                  {QStringLiteral("engineUnread"), engineUnreadForTracks(plans.front().enginePlaylistsUnread)},
                                  {QStringLiteral("sizesUnknown"), sizesUnknown},
                                  {QStringLiteral("twins"), static_cast<int>(twins)},
                                  {QStringLiteral("twinsGoing"), static_cast<int>(withTwins.size()) - static_cast<int>(twins)},
                                  {QStringLiteral("doubles"), doubles},
                                  {QStringLiteral("megabytes"), static_cast<int>((bytes + 1024 * 1024 - 1) / (1024 * 1024))}});
    });
    m_lookups.back().asksToDelete = true;
    return true;
}

bool PlaylistEditController::deleteTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                         const QString &title, const QStringList &playlistsNamed)
{
    return lookUpTrackDelete(rekordboxPath, enginePath, filePath, title, [=, this](const TrackDeletePlan &plan) {
        const std::vector<TrackToDelete> one{TrackToDelete{PlaylistTrack{filePath, title}, playlistsNamed}};
        stageTrackDeletes(rekordboxPath, enginePath, one, {&plan});
    });
}

bool PlaylistEditController::deleteTracks(const QString &rekordboxPath, const QString &enginePath,
                                          const QVariantList &tracks)
{
    std::vector<TrackToDelete> asked;
    for (const QVariant &entry : tracks) {
        const QVariantMap track = entry.toMap();
        asked.push_back({{track.value(QStringLiteral("filePath")).toString(), track.value(QStringLiteral("title")).toString()},
                         track.value(QStringLiteral("named")).toStringList()});
    }
    return requestTrackDeletes(rekordboxPath, enginePath, asked);
}

bool PlaylistEditController::requestTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                                                 const std::vector<TrackToDelete> &asked)
{
    setErrorMessage({});
    if (asked.empty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    PlaylistTracks tracks;
    std::map<QString, QStringList> named;
    for (const TrackToDelete &one : asked) {
        if (named.emplace(one.track.filePath, one.named).second) {
            tracks.push_back(one.track);
        }
    }
    const QString done = QStringLiteral("deleted");
    const std::optional<PlaylistTracks> allowed = withoutRefused(
        tracks, done, [this](const PlaylistTrack &track) { return trackDeleteBlocked(track.filePath, track.title); });
    if (!allowed) {
        return false;
    }
    lookUpTrackDeletes(rekordboxPath, enginePath, *allowed, [=, this](const std::vector<TrackDeletePlan> &plans) {
        std::map<QString, const TrackDeletePlan *> planOf;
        for (std::size_t i = 0; i < plans.size(); ++i) {
            planOf[(*allowed)[i].filePath] = &plans[i];
        }
        // Asked again: more may be staged by now, and the stick may have changed.
        const std::optional<PlaylistTracks> going = withoutRefused(*allowed, done, [&](const PlaylistTrack &track) {
            const QString blocked = trackDeleteBlocked(track.filePath, track.title);
            return blocked.isEmpty() ? trackDeleteRefusal(*planOf.at(track.filePath), track.title) : blocked;
        });
        if (!going) {
            return;
        }
        std::vector<TrackToDelete> staged;
        std::vector<const TrackDeletePlan *> theirs;
        for (const PlaylistTrack &track : *going) {
            staged.push_back({track, named.at(track.filePath)});
            theirs.push_back(planOf.at(track.filePath));
        }
        stageTrackDeletes(rekordboxPath, enginePath, staged, theirs);
    });
    return true;
}

void PlaylistEditController::stageTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                                               const std::vector<TrackToDelete> &going,
                                               const std::vector<const TrackDeletePlan *> &plans)
{
    struct Staged
    {
        QString id;
        FilesGoing files;
        StagedEditRequest request;
    };
    std::vector<Staged> all;
    std::set<QString> ids;
    std::vector<std::unique_ptr<PendingChange>> changes;
    for (std::size_t i = 0; i < going.size(); ++i) {
        const auto &[track, playlistsNamed] = going[i];
        DeleteTracksChange::Entry entry = plans[i]->entry;
        // Said by the title of the row that was clicked.
        entry.title = track.title.toStdString();
        Staged one;
        one.id = DeleteTracksChange::idForTrack(entry.filePath, !entry.otherFiles.empty());
        if (!ids.insert(one.id).second) {
            continue;  // another spelling of a file that goes already
        }
        one.files.emplace(application::normalizedPathKey(entry.filePath), entry.otherFiles);
        one.request.kind = QStringLiteral("deleteTrack");
        one.request.file = track.filePath;
        one.request.title = track.title;
        one.request.titles = playlistsNamed.join(FolderEntriesSeparator);
        std::set<std::string> named;
        for (const QString &playlist : playlistsNamed) {
            named.insert(playlist.toStdString());
        }
        changes.push_back(DeleteTracksChange::forTrack(rekordboxPath, enginePath, std::move(entry), std::move(named)));
        all.push_back(std::move(one));
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session reported why (another page's edits)
    }
    for (Staged &one : all) {
        m_staged.insert(one.id);
        m_trackDeletes[one.id] = std::move(one.files);
        record(one.id, std::move(one.request));
    }
    ++m_pendingRevision;
    emit pendingChanged();
}

bool PlaylistEditController::removeFromPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                                const QString &playlist, const QString &filePath, const QString &title,
                                                const QStringList &titles)
{
    return requestRemoval(rekordboxPath, enginePath, playlist, {{filePath, title}}, titles);
}

bool PlaylistEditController::removeTracksFromPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                                      const QString &playlist, const QVariantList &tracks,
                                                      const QStringList &titles)
{
    return requestRemoval(rekordboxPath, enginePath, playlist, tracksOf(tracks), titles);
}

bool PlaylistEditController::requestRemoval(const QString &rekordboxPath, const QString &enginePath,
                                            const QString &listed, const PlaylistTracks &asked,
                                            const QStringList &titles)
{
    const QString playlist = pathListedAs(listed, titles);
    const QString shown = shownForEdit();
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (playlist.isEmpty() || asked.empty() || (asked.size() == 1 && asked.front().filePath.isEmpty())
        || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    // Only one without a file is refused here.
    const std::optional<PlaylistTracks> allowed =
        withoutRefused(asked, QStringLiteral("removed"), [](const PlaylistTrack &) { return QString(); });
    if (!allowed) {
        return false;
    }
    const PlaylistTracks tracks = *allowed;
    if (importMakes(playlist)) {
        setErrorMessage(QStringLiteral("\"%1\" is made by the import waiting for Save. Save first, then take "
                                       "tracks out of it.")
                            .arg(playlist));
        return false;
    }
    // Nor is a track taken out of one: the playlist goes whole with its
    // folder. Asked again at the lookup.
    const auto going = [=, this]() {
        return trackEditGoingRefusal(namesOf(playlist), QStringLiteral("Removing a track from \"%1\"").arg(playlist));
    };
    if (const QString refusal = going(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const std::optional<domain::PlaylistPath> path = stickTitlesOf(playlist, titles);
    const std::string onStickAs = stickPathOf(playlist).toStdString();
    // Taken back before this one's turn, by the same key pressed twice: what
    // was only staged to be added has nothing more to be taken out.
    const std::map<QString, QString> addsAsked = addsStagedInto(playlist, tracks);
    const auto stage = [=, this](const PlaylistWhereabouts &where) {
        if (const QString refusal = going(); !refusal.isEmpty()) {
            setErrorMessage(refusal);
            return;
        }
        PlaylistTracks onStick = withoutLeaving(playlist, tracks);
        if (onStick.empty()) {
            m_replayNothingNeeded = true;
            return;
        }
        const std::map<QString, QString> adds = addsStagedInto(playlist, onStick);
        if (!adds.empty() || !addsAsked.empty()) {
            std::set<std::string> there;
            if (!where.having.isEmpty()) {
                if (!where.tracks) {
                    // Staged since the stick was asked: asked again.
                    requestRemoval(rekordboxPath, enginePath, listed, asked, titles);
                    return;
                }
                if (!where.tracks->error.isEmpty() || !where.tracks->unreadable.isEmpty()) {
                    setErrorMessage(QStringLiteral("Seabass could not read which tracks \"%1\" has on the stick, so nothing "
                                                   "is taken out of it. Check the stick (Library Health), then try again.")
                                        .arg(playlist));
                    return;
                }
                // As the list shows it: in another library alone, the person
                // sees only the add, and only that is taken back.
                const std::string library = shown.toStdString();
                const auto listedThere = [&](const domain::Track &row) {
                    return row.format == library
                        && std::any_of(row.playlists.begin(), row.playlists.end(), [&](const auto &membership) {
                               return membership.name == onStickAs;  // path-ok: removalFrom refuses two of this path
                           });
                };
                const domain::PlaylistTracksDeletion &plan = where.tracks->plan;
                for (const auto *some : {&plan.going, &plan.staying, &plan.unsure}) {
                    for (const domain::TrackInNoPlaylist &track : *some) {
                        if (library.empty() || std::any_of(track.rows.begin(), track.rows.end(), listedThere)) {
                            there.insert(application::normalizedPathKey(track.filePath));
                        }
                    }
                }
            }
            // One added again after it was staged out leaves by that removal
            // once the add is gone.
            std::erase_if(onStick, [&](const PlaylistTrack &track) {
                const bool wasAdded = adds.count(track.filePath) > 0 || addsAsked.count(track.filePath) > 0;
                return wasAdded
                    && (isRemovalStaged(playlist, track.filePath)
                        || there.count(application::normalizedPathKey(track.filePath.toStdString())) == 0);
            });
        }
        if (!onStick.empty()) {
            std::optional<PendingRemoval> out = removalFrom(playlist, titles, path, where);
            if (!out) {
                return;
            }
            out->shown = shown;
            std::vector<StagedTrack> staged;
            for (const PlaylistTrack &track : onStick) {
                staged.push_back(removalOf(rekordboxPath, enginePath, *out, track, QString()));
            }
            if (!stageTracks(std::move(staged))) {
                return;
            }
            sayOthersStay(playlist, out->only.others, onStick.size());
        }
        if (const std::size_t moves = takeBackAdds(adds); moves > 0 && !m_replaying) {
            emit movesTakenBack(movesStayText(playlist, moves));
        }
        takeBackUnneededCreate(playlist);
    };
    // What it holds on the stick is only read where that matters: every
    // catalog is read for it.
    if (addsAsked.empty()) {
        lookUp(rekordboxPath, enginePath, onStickAs, stage);
    } else {
        lookUpWithTracks(rekordboxPath, enginePath, onStickAs, path, stage);
    }
    return true;
}

std::optional<PlaylistEditController::PendingRemoval> PlaylistEditController::removalFrom(
    const QString &playlist, const QStringList &titles, const std::optional<domain::PlaylistPath> &path,
    const PlaylistWhereabouts &where)
{
    const PlaylistReach reach = trackEditReach(where, path);
    if (const QString refusal = trackEditRefusal(playlist, reach); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return std::nullopt;
    }
    if (reach.libraries.isEmpty()) {
        setErrorMessage(QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist));
        return std::nullopt;
    }
    if (!where.several.isEmpty()) {
        setErrorMessage(ambiguous(playlist, where.several));
        return std::nullopt;
    }
    const OnlyPlaylist only{titlesAtSave(playlist, titles, reach), reach.others};
    if (const QString unknown = trackEditUnknown(playlist, only); !unknown.isEmpty()) {
        setErrorMessage(unknown);
        return std::nullopt;
    }
    return PendingRemoval{playlist, reach.libraries, only, QString()};
}

bool PlaylistEditController::renamePlaylist(const QString &rekordboxPath,
                                            const QString &enginePath,
                                            const QString &listed,
                                            const QString &newName,
                                            const QStringList &titles)
{
    const QString playlist = pathListedAs(listed, titles);
    setErrorMessage({});
    if (const QString refusal = oldNameRefusal({playlist}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    QString why;
    const QString name = QString::fromStdString(typedPlaylistName(toStdTitles(titles), playlistName(newName, why).toStdString()));
    if (name.isEmpty()) {
        setErrorMessage(why);
        return false;
    }
    if (playlist.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    // The new path is the old one's folders and the new name. Where the
    // folders end, the titles say (a title may hold a "/"); without them
    // a "/" in the old path is not known to part two titles, so nothing
    // is guessed (#324).
    // One not made yet is at the top level: its name is its one title.
    QString renamed;
    if (isNewPlaylistStaged(playlist)) {
        renamed = name;
    } else if (!titles.isEmpty() && titles.join(QLatin1Char('/')) == playlist) {
        renamed = (titles.mid(0, titles.size() - 1) + QStringList{name}).join(QLatin1Char('/'));
    } else if (playlist.contains(QLatin1Char('/'))) {
        setErrorMessage(QStringLiteral("\"%1\" is not renamed: without its titles Seabass cannot tell a playlist "
                                       "inside a folder from one whose name holds a \"/\". Open Browse Library "
                                       "again and rename it once more.")
                            .arg(playlist));
        return false;
    } else {
        renamed = name;
    }
    if (renamed == playlist) {
        return true;  // the name it has: nothing to stage
    }
    // What already takes the new path in what is staged; checked when
    // asked and again when the lookup's turn comes.
    const auto taken = [=, this]() -> QString {
        if (const QString conflict = treeNameConflict(namesOf(playlist) + QStringList{renamed}); !conflict.isEmpty()) {
            return conflict;
        }
        if (const QString conflict = movedFolderTakes(renamed, playlist); !conflict.isEmpty()) {
            return conflict;
        }
        if (isNewPlaylistStaged(renamed)) {
            return QStringLiteral("\"%1\" is already waiting to be created.").arg(renamed);
        }
        if (const QString like = stagedLookAlike(renamed, false, playlist); !like.isEmpty()) {
            return like + QStringLiteral(" Choose another name.");
        }
        for (const Rename &r : m_renames) {
            if (r.to == renamed) {
                return QStringLiteral("\"%1\" is the new name of \"%2\" already.").arg(renamed, r.from);
            }
            // The other one of that path: the two changes have one id, and
            // this one would replace it.
            if (r.path == playlist && r.from != listed && m_staged.count(r.id) > 0) {
                return QStringLiteral("\"%1\" is being renamed to \"%2\". Save that first to rename \"%3\".")
                    .arg(r.from, r.to, listed);
            }
        }
        return {};
    };
    if (const QString refusal = taken(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    if (isPlaylistStaged(playlist)) {
        setErrorMessage(QStringLiteral("\"%1\" is staged to be deleted. Keep it first to rename it.").arg(playlist));
        return false;
    }
    // Some libraries have it under this name already: renamed, it would
    // be made under the new name in the others only. Made in every
    // library, it is renamed as any new playlist is.
    // Asked again when the lookup's turn comes: an add queued before it
    // may stage the create by then.
    const auto madeWhereMissing = [=, this]() -> QString {
        const auto made = m_madeWhereMissing.find(playlist);
        if (made == m_madeWhereMissing.end() || made->second.isEmpty() || !isNewPlaylistStaged(playlist)) {
            return {};
        }
        return QStringLiteral("\"%1\" is on the stick in %2, and waits to be made by Save in the other "
                              "libraries. Save first, then rename it.")
            .arg(playlist, spokenNames(made->second));
    };
    if (const QString refusal = madeWhereMissing(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const auto renameOf = [this](const QString &shown) {
        return std::find_if(m_renames.begin(), m_renames.end(), [&](const Rename &r) { return r.to == shown; });
    };
    // A second rename replaces the first (the same change id, at the
    // first's place in the order), and edits staged under the first's new
    // name would then address a name nothing gives it.
    if (const auto earlier = renameOf(playlist); earlier != m_renames.end()) {
        if (!editsOfPlaylist(playlist).empty() || !editsUnder(*earlier).empty() || m_staged.count(DeletePlaylistChange::idFor(playlist.toStdString())) > 0) {
            setErrorMessage(QStringLiteral("\"%1\" has edits staged under its new name. Save them first, or take them "
                                           "back, to rename it again.")
                                .arg(playlist));
            return false;
        }
        if (renamed == earlier->path) {
            keepPlaylistName(playlist);  // back to the name the stick has
            return true;
        }
    }
    // Nested renames would each have to know the other's order. What this
    // one holds is known only once the stick was read (`inside`).
    const auto nested = [=, this](const QStringList &inside) -> QString {
        for (const Rename &r : m_renames) {
            if (r.to != playlist && (r.gives(playlist) || inside.contains(r.path))) {
                return QStringLiteral("\"%1\" is being renamed to \"%2\". Save that first to rename \"%3\".")
                    .arg(r.from, r.to, playlist);
            }
        }
        return {};
    };
    if (const QString refusal = nested({}); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    const QString from = stickPathOf(playlist);
    const auto before = renameOf(playlist);
    const QString listedBefore = before == m_renames.end() ? listed : before->from;
    // The stick's path as titles, kept with the staged rename so that a
    // restart makes it again (renamed in this session, the folders are
    // the same and only the last title is the stick's).
    QStringList fromTitles;
    if (titles.size() > 1 && renamed.contains(QLatin1Char('/'))) {
        const QStringList folders = titles.mid(0, titles.size() - 1);
        const QString prefix = folders.join(QLatin1Char('/')) + QLatin1Char('/');
        if (from.startsWith(prefix) && from.size() > prefix.size()) {
            fromTitles = folders + QStringList{from.mid(prefix.size())};
        }
    } else if (titles.size() == 1) {
        fromTitles = QStringList{from};
    }
    lookUp(rekordboxPath, enginePath, from.toStdString(), renamed.toStdString(),
           [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &there) {
               if (const QString refusal = taken(); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               // #420: unless it is the one a pairing names this for.
               if (!there.having.isEmpty() && !(where.reach && where.reach->joinsPaired)) {
                   setErrorMessage(QStringLiteral("There is already a playlist or folder that reads \"%1\" (in %2). "
                                                  "Choose another name.")
                                       .arg(renamed, displayNames(there.having)));
                   return;
               }
               // The same name with its accents stored another way is the
               // name the stick has (#512); the playlist itself is not
               // another, so its own spelling may be put right.
               if (const std::string same = sameNameWords(there, "Choose another name.", from.toStdString());
                   !same.empty() && !(where.reach && where.reach->joinsPaired)) {
                   setErrorMessage(QString::fromStdString(same));
                   return;
               }
               if (const QString refusal = madeWhereMissing(); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               // One like it but for capitals: renamed all the same, and said.
               const QString capitalsLike = stagedLookAlike(renamed, true, playlist);
               const std::string capitals = capitalsOnlyWords(
                   there,
                   "\"" + playlist.toStdString() + "\" is renamed \"" + renamed.toStdString()
                       + "\" all the same when you Save. If you meant that one, take the rename back.",
                   from.toStdString());
               const auto sayCapitals = [=, this]() {
                   if (!capitals.empty()) {
                       notifyLookAlike(QString::fromStdString(capitals));
                   } else if (!capitalsLike.isEmpty()) {
                       notifyLookAlike(capitalsLike
                                       + QStringLiteral(" \"%1\" is renamed \"%2\" all the same when you Save. If you "
                                                        "meant that one, take the rename back.")
                                             .arg(playlist, renamed));
                   }
               };
               if (isNewPlaylistStaged(playlist)) {
                   renameNewPlaylist(playlist, renamed);
                   if (isNewPlaylistStaged(renamed)) {
                       sayCapitals();
                   }
                   return;
               }
               // The import makes it in the libraries that lack it: renamed
               // in the others, Save would leave it under two names. Asked
               // before the lookup: a playlist only the import makes is on
               // no library yet, and still says why it waits (#547).
               if (importMakes(playlist)) {
                   setErrorMessage(QStringLiteral("\"%1\" waits to be made by Save in the libraries that lack it. "
                                                  "Save first, then rename it.")
                                       .arg(playlist));
                   return;
               }
               if (where.having.isEmpty()) {
                   setErrorMessage(QStringLiteral("No library on the stick has a playlist \"%1\".").arg(playlist));
                   return;
               }
               if (!where.several.isEmpty()) {
                   setErrorMessage(ambiguous(playlist, where.several));
                   return;
               }
               // The same folder in two formats: a folder in rekordbox or
               // OneLibrary, in Engine a playlist holding others. Renamed in
               // Engine alone, the playlists inside would be under the new
               // name there and under the old one in the others.
               // A library where the path is another playlist, of other
               // titles, has no part in this: it keeps its name there (#324).
               QStringList others;
               if (!fromTitles.isEmpty()) {
                   const std::vector<std::string> wanted = toStdTitles(fromTitles);
                   for (const auto &[library, theirs] : where.titles) {
                       if (theirs != wanted) {
                           others << library;
                       }
                   }
               }
               const auto foldersHere = [&] {
                   QStringList here;
                   for (const QString &library : where.folders) {
                       if (!others.contains(library)) {
                           here << library;
                       }
                   }
                   return here;
               }();
               QStringList holding;
               for (const QString &library : where.holdingOthers) {
                   if (!where.folders.contains(library) && !others.contains(library)) {
                       holding << library;
                   }
               }
               // Refused whether or not the folder holds playlists itself:
               // an empty folder left under the old name beside Engine's
               // renamed one is the same split, only less visible.
               if (!foldersHere.isEmpty() && !holding.isEmpty()) {
                   setErrorMessage(QStringLiteral("\"%1\" is not renamed. In %2 it is a folder, and in %3 a playlist "
                                                  "holding other playlists: renamed in %3 only, it would be "
                                                  "\"%4\" there and still \"%1\" in %2. Rename the folder in "
                                                  "rekordbox and the playlist in Engine DJ instead.")
                                       .arg(playlist, spokenNames(foldersHere), spokenNames(holding), renamed));
                   return;
               }
               // A folder of that name (rekordbox, OneLibrary) is not this
               // playlist: it keeps its name, and the person is told.
               QStringList libraries;
               QStringList folders;
               for (const QString &library : where.having) {
                   if (!others.contains(library)) {
                       (foldersHere.contains(library) ? folders : libraries) << library;
                   }
               }
               QStringList words;
               if (!folders.isEmpty()) {
                   words << QStringLiteral("In %1 it is a folder, not a playlist, and it keeps its name.")
                                .arg(spokenNames(folders));
               }
               if (!others.isEmpty()) {
                   words << QStringLiteral("In %1 it is another playlist, with other folders and another name that "
                                           "only read the same, and it keeps its name.")
                                .arg(spokenNames(others));
               }
               const QString folderWords = words.join(QLatin1Char(' '));
               if (libraries.isEmpty()) {
                   setErrorMessage(QStringLiteral("\"%1\" is not renamed. %2").arg(playlist, folderWords));
                   return;
               }
               if (const QString refusal = smartlistsRefusalFor(playlist, QStringLiteral("renamed"), libraries, where); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               // Two playlists of one spelling: an edit of either could not
               // say which it means (#324).
               // What Engine's playlist holds goes along only if it is renamed.
               const bool reaches = where.reach && !others.contains(QStringLiteral("engine"));
               if (reaches && !where.reach->taken.isEmpty()) {
                   setErrorMessage(QStringLiteral("\"%1\" is not renamed: a playlist inside it would read as \"%2\", "
                                                  "a name the stick has already. Choose another name.")
                                       .arg(playlist, where.reach->taken.first()));
                   return;
               }
               const QStringList inside = reaches ? where.reach->inside : QStringList();
               if (const QString refusal = nested(inside); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               auto change = std::make_unique<RenamePlaylistChange>(rekordboxPath, enginePath, from.toStdString(),
                                                                    name.toStdString(), libraries,
                                                                    toStdTitles(fromTitles));
               change->sayLeftAlone(folders, others);  // said by the save's summary as well
               change->holdsOthers(!inside.isEmpty());
               if (!m_session->stage(std::move(change))) {
                   return;
               }
               // The row it is of. Asked for by path and place (a rename kept
               // over a crash), and no other playlist has the path by now:
               // Browse lists it by the path alone.
               const bool onlyOne = where.toldApart.isEmpty() && others.isEmpty();
               const QString row = onlyOne ? pathListedAs(listedBefore, fromTitles) : listedBefore;
               const QString id = RenamePlaylistChange::idFor(from.toStdString());
               m_staged.insert(id);
               std::erase_if(m_renames, [&](const Rename &r) { return r.id == id; });
               m_renames.push_back({id, row, renamed, from, inside});
               // Under the path the stick has: a second rename replaces the
               // first in place, and is made again from the stick's name.
               record(id, {QStringLiteral("rename"), row, QString(), fromTitles.join(PlaylistFileSeparator), -1, name});
               ++m_pendingRevision;
               emit pendingChanged();
               if (where.reach && where.reach->joinsPaired) {
                   notify(joinedWords(playlist, renamed));
               }
               if (!folderWords.isEmpty()) {
                   notify(QStringLiteral("\"%1\" is renamed \"%2\" in %3 when you Save. %4")
                              .arg(playlist, renamed, spokenNames(libraries), folderWords));
               }
               sayCapitals();
           },
           /*withReach=*/true, {},
           fromTitles.isEmpty() ? std::nullopt : domain::PlaylistPath::of(toStdTitles(fromTitles)));
    return true;
}

bool PlaylistEditController::renameFolder(const QString &rekordboxPath, const QString &enginePath,
                                          const QStringList &titles, const QString &newName)
{
    setErrorMessage({});
    QString why;
    const QString name = QString::fromStdString(typedPlaylistName({}, playlistName(newName, why).toStdString()));
    if (name.isEmpty()) {
        setErrorMessage(why);
        return false;
    }
    if (titles.isEmpty() || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    const QString folder = titles.join(QLatin1Char('/'));
    const QString renamed = (titles.mid(0, titles.size() - 1) + QStringList{name}).join(QLatin1Char('/'));
    if (renamed == folder) {
        return true;  // the name it has: nothing to stage
    }
    // Everything at or in the folder that waits for Save: the rename
    // would leave it addressing a name nothing gives it any more.
    const auto waiting = [=, this]() -> QString {
        if (const QString refusal = folderDeleteRefusal({folder}, QStringLiteral("Renaming \"%1\"").arg(folder));
            !refusal.isEmpty()) {
            return refusal;
        }
        if ((m_session && m_session->pendingIds().contains(CreateFolderChange::idFor(folder.toStdString())))
            || isNewPlaylistStaged(folder)) {
            return QStringLiteral("\"%1\" waits to be created. Save first, then rename it.").arg(folder);
        }
        if (const QString conflict = treeNameConflict({folder, renamed}); !conflict.isEmpty()) {
            return conflict;
        }
        if (const QString conflict = movedFolderTakes(renamed, folder); !conflict.isEmpty()) {
            return conflict;
        }
        if (isNewPlaylistStaged(renamed)) {
            return QStringLiteral("\"%1\" is already waiting to be created.").arg(renamed);
        }
        if (const QString like = stagedLookAlike(renamed, false, folder); !like.isEmpty()) {
            return like + QStringLiteral(" Choose another name.");
        }
        for (const Rename &r : m_renames) {
            if (m_staged.count(r.id) == 0) {
                continue;
            }
            if (r.to == renamed) {
                return QStringLiteral("\"%1\" is the new name of \"%2\" already.").arg(renamed, r.from);
            }
            if (within(r.path, folder) || within(folder, r.path) || within(r.to, folder) || within(folder, r.to)) {
                return QStringLiteral("\"%1\" is being renamed to \"%2\". Save that first to rename \"%3\".")
                    .arg(r.from, r.to, folder);
            }
        }
        if (!editsAddressing([&](const QString &p) { return within(p, folder); }).empty()) {
            return QStringLiteral("Playlists in \"%1\" have edits waiting. Save them first, or take them back, to "
                                  "rename the folder.")
                .arg(folder);
        }
        return {};
    };
    if (const QString refusal = waiting(); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return false;
    }
    lookUp(rekordboxPath, enginePath, folder.toStdString(), renamed.toStdString(),
           [=, this](const PlaylistWhereabouts &where, const PlaylistWhereabouts &there) {
               if (const QString refusal = waiting(); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               // #420: unless it is the one a pairing names this for.
               if (!there.having.isEmpty() && !(where.reach && where.reach->joinsPaired)) {
                   setErrorMessage(QStringLiteral("There is already a playlist or folder that reads \"%1\" (in %2). "
                                                  "Choose another name.")
                                       .arg(renamed, displayNames(there.having)));
                   return;
               }
               // The same name with its accents stored another way (#512),
               // the folder's own spelling apart.
               if (const std::string same = sameNameWords(there, "Choose another name.", folder.toStdString());
                   !same.empty() && !(where.reach && where.reach->joinsPaired)) {
                   setErrorMessage(QString::fromStdString(same));
                   return;
               }
               if (!where.several.isEmpty()) {
                   setErrorMessage(ambiguous(folder, where.several));
                   return;
               }
               // Engine's node is the folder when it holds other
               // playlists; a playlist of that path anywhere else is not
               // this folder and keeps its name, said (the playlist's own
               // Rename renames it).
               QStringList libraries;
               QStringList playlists;
               for (const QString &library : where.having) {
                   const bool folderThere = library == QLatin1String("engine") ? where.holdingOthers.contains(library)
                                                                              : where.folders.contains(library);
                   (folderThere ? libraries : playlists) << library;
               }
               const bool aFolder = !where.folders.isEmpty() || where.holdingOthers.contains(QStringLiteral("engine"));
               if (libraries.isEmpty() || !aFolder) {
                   setErrorMessage(where.having.isEmpty()
                                       ? QStringLiteral("No library on the stick has a folder \"%1\". Open "
                                                        "Browse Library again to see what it holds.")
                                             .arg(folder)
                                       : QStringLiteral("\"%1\" is not renamed: it is not a folder in any library "
                                                        "on the stick. Rename it as a playlist instead.")
                                             .arg(folder));
                   return;
               }
               if (const QString refusal = smartlistsRefusalFor(folder, QStringLiteral("renamed"), libraries, where); !refusal.isEmpty()) {
                   setErrorMessage(refusal);
                   return;
               }
               if (where.reach && !where.reach->taken.isEmpty()) {
                   setErrorMessage(QStringLiteral("\"%1\" is not renamed: a playlist inside it would read as \"%2\", "
                                                  "a name the stick has already. Choose another name.")
                                       .arg(folder, where.reach->taken.first()));
                   return;
               }
               const QStringList inside = where.reach ? where.reach->inside : QStringList();
               auto change = std::make_unique<RenameFolderChange>(rekordboxPath, enginePath, toStdTitles(titles),
                                                                  name.toStdString(), libraries);
               change->sayLeftAlone(playlists, {});
               if (!m_session->stage(std::move(change))) {
                   return;
               }
               const QString id = RenameFolderChange::idFor(folder.toStdString());
               m_staged.insert(id);
               std::erase_if(m_renames, [&](const Rename &r) { return r.id == id; });
               m_renames.push_back({id, folder, renamed, folder, inside});
               record(id, {QStringLiteral("rename-folder"), folder, QString(), titles.join(PlaylistFileSeparator), -1,
                           name});
               ++m_pendingRevision;
               emit pendingChanged();
               if (where.reach && where.reach->joinsPaired) {
                   notify(joinedWords(folder, renamed));
               }
               if (!playlists.isEmpty()) {
                   notify(QStringLiteral("\"%1\" is renamed \"%2\" in %3 when you Save. In %4 it is a playlist, "
                                         "not a folder, and it keeps its name.")
                              .arg(folder, renamed, spokenNames(libraries), spokenNames(playlists)));
               }
               if (const std::string capitals = capitalsOnlyWords(
                       there,
                       "\"" + folder.toStdString() + "\" is renamed \"" + renamed.toStdString()
                           + "\" all the same when you Save. If you meant that one, take the rename back.",
                       folder.toStdString());
                   !capitals.empty()) {
                   notifyLookAlike(QString::fromStdString(capitals));
               }
           },
           /*withReach=*/true, {}, domain::PlaylistPath::of(toStdTitles(titles)), /*folderReach=*/true);
    return true;
}

void PlaylistEditController::renameNewPlaylist(const QString &playlist, const QString &renamed)
{
    const auto create = m_creates.find(playlist);
    if (create == m_creates.end()) {
        return;
    }
    // Refused whole while a save writes: the session unstages nothing then,
    // and the edits forgotten below would stay on its list, staged under
    // the old name with nothing here that knows them.
    if (m_session && m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return;
    }
    // Its edits in the order they were staged, across the three lists:
    // staged again after the create, as they were.
    std::vector<Edit> edits;
    for (const auto *list : {&m_additions, &m_removals, &m_moves}) {
        for (const Edit &e : *list) {
            if (e.playlist == playlist && m_staged.count(e.id) > 0) {
                edits.push_back(e);
            }
        }
    }
    std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.sequence < b.sequence; });
    const auto remakeCreate = create->second;
    const std::string name = renamed.toStdString();
    const QString createId = CreatePlaylistChange::idFor(name);

    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.push_back(remakeCreate(name));
    std::set<QString> staged{createId};
    QStringList dropped{CreatePlaylistChange::idFor(playlist.toStdString())};
    std::vector<std::pair<QString, StagedEditRequest>> requests;
    requests.push_back({createId, {QStringLiteral("create"), renamed}});
    for (Edit &e : edits) {
        const auto kept = m_requests.find(e.id);
        auto change = changeOf(e, kept == m_requests.end() ? StagedEditRequest() : kept->second, renamed);
        dropped << e.id;
        e.id = change->id();
        e.playlist = renamed;
        staged.insert(e.id);
        changes.push_back(std::move(change));
        // The call made again under the new name, as the page would ask for
        // it now.
        if (kept != m_requests.end()) {
            StagedEditRequest request = kept->second;
            request.playlist = renamed;
            request.titles.clear();
            // Under its new name it is an ordinary playlist.
            if (request.kind == QLatin1String("add-where-missing")) {
                request.kind = QStringLiteral("add");
            }
            requests.push_back({e.id, std::move(request)});
        }
    }
    // The removals of its moves behind their adds again. One goes where its
    // add is not staged, and where the track was put back since.
    std::vector<Edit> outs;
    std::set<QString> again;
    for (const Edit &r : m_removals) {
        const auto kept = m_requests.find(r.id);
        if (kept == m_requests.end() || m_staged.count(r.id) == 0 || kept->second.moveTo != playlist) {
            continue;
        }
        if (staged.count(AddToPlaylistChange::idFor(name, r.file.toStdString())) == 0 || addedSince(r)) {
            dropped << r.id;
            continue;
        }
        StagedEditRequest request = kept->second;
        request.moveTo = renamed;
        changes.push_back(changeOf(r, request, r.playlist));
        requests.push_back({r.id, std::move(request)});
        again.insert(r.id);
        outs.push_back(r);
    }

    // All of it in one step, and the old ones taken back only once the new
    // ones are staged: refused, everything is as it was.
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session reported why
    }
    m_session->unstageAll(dropped);
    for (const QString &id : dropped) {
        m_staged.erase(id);
    }
    m_staged.insert(staged.begin(), staged.end());
    m_creates[renamed] = remakeCreate;
    // A rename moves a staged create to the end of the list.
    m_newPlaylists << renamed;
    forgetUnstagedNewPlaylists();
    for (auto &[id, request] : requests) {
        record(id, std::move(request));
    }
    for (Edit &e : edits) {
        // By its kind: an add at a place is an add, not a move.
        auto &list = e.id.startsWith(QStringLiteral("addcue:add-to-playlist:"))    ? m_additions
                     : e.id.startsWith(QStringLiteral("addcue:move-in-playlist:")) ? m_moves
                                                                                   : m_removals;
        list.push_back(std::move(e));
    }
    std::erase_if(m_removals, [&again](const Edit &r) { return again.count(r.id) > 0; });
    for (Edit &r : outs) {
        r.sequence = ++m_sequence;
        m_removals.push_back(std::move(r));
    }
    ++m_pendingRevision;
    emit pendingChanged();
}

void PlaylistEditController::keepPlaylistName(const QString &playlist)
{
    const auto rename = std::find_if(m_renames.begin(), m_renames.end(), [&](const Rename &r) {
        return (r.from == playlist || r.to == playlist) && m_staged.count(r.id) > 0;
    });
    if (rename == m_renames.end()) {
        return;
    }
    const Rename taken = *rename;
    // The edits asked for under the new name, in it or inside it, would
    // find nothing at Save.
    for (const QString &id : editsUnder(taken)) {
        unstage(id);
    }
    unstage(taken.id);
}

bool PlaylistEditController::isRenameStaged(const QString &playlist) const
{
    return std::any_of(m_renames.begin(), m_renames.end(), [&](const Rename &r) {
        return (r.from == playlist || r.to == playlist) && m_staged.count(r.id) > 0;
    });
}

QVariantMap PlaylistEditController::pendingRenames() const
{
    QVariantMap renames;
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) > 0) {
            renames[r.from] = r.to;
        }
    }
    return renames;
}

bool PlaylistEditController::within(const QString &path, const QString &folder)
{
    return path == folder || path.startsWith(folder + QLatin1Char('/'));  // path-ok: by spelling, so a doubt refuses; where a write follows, Rename::gives() also asks the tree
}

void PlaylistEditController::moveMade(const QString &from, const QString &to)
{
    if (from.isEmpty()) {
        return;
    }
    std::map<QString, bool> moved;
    for (auto it = m_madeAsFolder.begin(); it != m_madeAsFolder.end();) {
        if (within(it->first, from)) {
            if (!to.isEmpty()) {
                moved[to + it->first.mid(from.size())] = it->second;
            }
            it = m_madeAsFolder.erase(it);
        } else {
            ++it;
        }
    }
    // What was made at the paths they land on is gone (a move or rename
    // into a taken name is refused): the newest write wins.
    for (const auto &[path, folder] : moved) {
        m_madeAsFolder[path] = folder;
    }
}

bool PlaylistEditController::madeAs(const QString &path, bool folder) const
{
    const auto it = m_madeAsFolder.find(path);
    return it != m_madeAsFolder.end() && it->second == folder;
}

QString PlaylistEditController::renamedTargetRefusal(const QString &target) const
{
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) == 0 || !r.gives(target)) {
            continue;
        }
        if (target == r.to) {
            return QStringLiteral("\"%1\" is the new name of \"%2\", given when you Save. Save first, then try "
                                  "again.")
                .arg(target, r.path);
        }
        return QStringLiteral("\"%1\" is in \"%2\", which is \"%3\" until you Save. Save first, then try again.")
            .arg(target, r.to, r.path);
    }
    return {};
}

QString PlaylistEditController::oldNameRefusal(const QStringList &shown) const
{
    for (const QString &path : shown) {
        if (path.isEmpty()) {
            continue;
        }
        for (const Rename &r : m_renames) {
            // Only what the rename takes along: a twin that reads the
            // renamed path, or a top-level "Box/x" beside a renamed "Box",
            // is another playlist and keeps its name (#324). The renamed
            // playlist itself is left to the checks that tell twins apart.
            if (m_staged.count(r.id) == 0 || path == r.path || !within(path, r.path) || !r.inside.contains(path)
                || r.gives(path)) {
                continue;
            }
            return QStringLiteral("\"%1\" is in \"%2\", which waits to be renamed \"%3\": until you Save it is "
                                  "\"%4\". Edit it there, or Save first.")
                .arg(path, r.path, r.to, r.to + path.mid(r.path.size()));
        }
    }
    return {};
}

bool PlaylistEditController::Rename::gives(const QString &shown) const
{
    return shown == to || (within(shown, to) && inside.contains(path + shown.mid(to.size())));
}

const PlaylistEditController::Rename *PlaylistEditController::renameGiving(const QString &shown) const
{
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) > 0 && r.gives(shown)) {
            return &r;
        }
    }
    return nullptr;
}

QString PlaylistEditController::stickPathOf(const QString &shown) const
{
    const Rename *r = renameGiving(shown);
    return r ? r->path + shown.mid(r->to.size()) : shown;
}

std::optional<domain::PlaylistPath> PlaylistEditController::stickTitlesOf(const QString &shown, const QStringList &titles) const
{
    if (titles.isEmpty() || titles.join(QLatin1Char('/')) != shown) {
        return std::nullopt;
    }
    const Rename *r = renameGiving(shown);
    if (!r) {
        return domain::PlaylistPath::of(toStdTitles(titles));
    }
    // The renamed one is `shown` itself or a folder it lies in: its folders
    // are as on the stick, and only its own title is another there.
    QString above;
    for (qsizetype i = 0; i < titles.size(); ++i) {
        if (above + titles.at(i) == r->to && r->path.startsWith(above) && r->path.size() > above.size()) {
            QStringList stick = titles;
            stick[i] = r->path.mid(above.size());
            return domain::PlaylistPath::of(toStdTitles(stick));
        }
        above += titles.at(i) + QLatin1Char('/');
    }
    // Not the renamed one, nor in it: no library has these titles at the
    // path the rename maps back to, so nothing there is taken for it.
    return domain::PlaylistPath::of(toStdTitles(titles));
}

std::optional<domain::PlaylistPath> PlaylistEditController::titlesAtSave(const QString &shown, const QStringList &titles,
                                                                         const PlaylistReach &reach) const
{
    if (!titles.isEmpty() && titles.join(QLatin1Char('/')) == shown) {
        return domain::PlaylistPath::of(toStdTitles(titles));
    }
    const Rename *r = renameGiving(shown);
    if (!r || !reach.path) {
        return reach.path;
    }
    // Looked up under the stick's name: by this change's turn the save has
    // renamed it, or the folder it lies in, so that title is the new one.
    std::vector<std::string> renamed = reach.path->titles();
    QString above;
    for (std::string &title : renamed) {
        const QString stick = QString::fromStdString(title);
        if (above + stick == r->path && r->to.startsWith(above)) {
            title = r->to.mid(above.size()).toStdString();
            return domain::PlaylistPath::of(std::move(renamed));
        }
        above += stick + QLatin1Char('/');
    }
    return std::nullopt;
}

QString PlaylistEditController::keptTitles(const QString &shown, const QStringList &titles, const PlaylistReach &reach) const
{
    return joinedForKeeping(titlesAtSave(shown, titles, reach));
}

QString PlaylistEditController::joinedForKeeping(const std::optional<domain::PlaylistPath> &path)
{
    QStringList kept;
    if (path) {
        for (const std::string &title : path->titles()) {
            kept << QString::fromStdString(title);
        }
    }
    return kept.join(PlaylistFileSeparator);
}

void PlaylistEditController::sayOthersStay(const QString &playlist, const QStringList &others,
                                           std::size_t staged)
{
    // Once while edits of the playlist wait, not for every track.
    if (!others.isEmpty() && editsOfPlaylist(playlist).size() == staged) {
        notify(QStringLiteral("In %1 \"%2\" is another playlist, with other folders and another name that only read "
                              "the same, and it stays as it is.")
                   .arg(spokenNames(others), playlist));
    }
}

std::vector<QString> PlaylistEditController::editsUnder(const Rename &rename) const
{
    return editsAddressing([&](const QString &name) {
        const Rename *r = renameGiving(name);
        return r && r->id == rename.id;
    });
}

QStringList PlaylistEditController::namesOf(const QString &shown) const
{
    QStringList names{shown};
    if (const QString stick = stickPathOf(shown); stick != shown) {
        names << stick;
    }
    return names;
}

std::vector<QString> PlaylistEditController::editsAddressing(const QString &path) const
{
    return editsAddressing([&](const QString &name) {
        return within(name, path);
    });
}

std::vector<QString> PlaylistEditController::editsOfPlaylist(const QString &playlist) const
{
    return editsAddressing([&](const QString &name) {
        return name == playlist;
    });
}

QStringList PlaylistEditController::newFolderHolds(const QString &path, QStringList *moved) const
{
    QStringList holds{path};
    const auto folder = m_requests.find(CreateFolderChange::idFor(path.toStdString()));
    if (folder == m_requests.end()) {
        return holds;
    }
    // A request's `title` holds its parent's titles, `playlist` the name
    // (a new folder) or the node's titles (a move).
    QStringList folderTitles = folder->second.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
    folderTitles << folder->second.playlist;
    for (const auto &[id, request] : m_requests) {
        if (m_staged.count(id) == 0) {
            continue;
        }
        QStringList titles = request.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
        if (request.kind == QLatin1String("create-folder")) {
            titles << request.playlist;
        } else if (request.kind == QLatin1String("move-playlist")) {
            titles << request.playlist.section(PlaylistFileSeparator, -1);
        } else {
            continue;
        }
        if (titles.size() > folderTitles.size() && titles.mid(0, folderTitles.size()) == folderTitles) {
            holds << titles.join(QLatin1Char('/'));
            if (moved && request.kind == QLatin1String("move-playlist")) {
                *moved << holds.last();
            }
        }
    }
    return holds;
}

std::vector<QString> PlaylistEditController::editsAddressing(const std::function<bool(const QString &)> &addresses) const
{
    std::vector<QString> ids;
    for (const auto *list : {&m_additions, &m_removals, &m_moves}) {
        for (const Edit &e : *list) {
            if (addresses(e.playlist) && m_staged.count(e.id) > 0) {
                ids.push_back(e.id);
            }
        }
    }
    // A playlist's delete, and the delete of its tracks staged with it.
    for (const QString &id : m_staged) {
        for (const QString &prefix : {DeleteTracksChange::idForPlaylist(std::string()), DeletePlaylistChange::idFor(std::string())}) {
            if (id.startsWith(prefix) && addresses(id.mid(prefix.size()))) {
                ids.push_back(id);
                break;
            }
        }
    }
    return ids;
}

void PlaylistEditController::lookUp(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                                    std::function<void(const PlaylistWhereabouts &)> then)
{
    m_lookups.push_back({rekordboxPath, enginePath, playlist, std::string(), {},
                         [then = std::move(then)](const PlaylistWhereabouts &where, const PlaylistWhereabouts &) {
                             then(where);
                         }});
    runNextLookup();
}

void PlaylistEditController::lookUp(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                                    const std::string &also,
                                    std::function<void(const PlaylistWhereabouts &, const PlaylistWhereabouts &)> then,
                                    bool withReach, std::function<void(const QString &)> refused,
                                    const std::optional<domain::PlaylistPath> &path, bool folderReach, bool withSmartlists)
{
    Lookup lookup{rekordboxPath, enginePath, playlist, also, {}, std::move(then)};
    lookup.withReach = withReach;
    lookup.folderReach = folderReach;
    lookup.withSmartlists = withSmartlists || withReach;
    lookup.path = path;
    lookup.refused = std::move(refused);
    m_lookups.push_back(std::move(lookup));
    runNextLookup();
}

void PlaylistEditController::lookUpWithFiles(
    const QString &rekordboxPath, const QString &enginePath, const std::string &playlist, const std::string &also,
    std::vector<std::string> files,
    std::function<void(const PlaylistWhereabouts &, const PlaylistWhereabouts &)> then)
{
    m_lookups.push_back({rekordboxPath, enginePath, playlist, also, std::move(files), std::move(then)});
    runNextLookup();
}

void PlaylistEditController::lookUpWithTracks(const QString &rekordboxPath, const QString &enginePath,
                                              const std::string &playlist, const std::optional<domain::PlaylistPath> &path,
                                              std::function<void(const PlaylistWhereabouts &)> then)
{
    Lookup lookup{rekordboxPath, enginePath, playlist, std::string(), {},
                  [then = std::move(then)](const PlaylistWhereabouts &where, const PlaylistWhereabouts &) {
                      then(where);
                  }};
    lookup.withTracks = true;
    lookup.path = path;
    m_lookups.push_back(std::move(lookup));
    runNextLookup();
}

void PlaylistEditController::lookUpFolder(const QString &rekordboxPath, const QString &enginePath,
                                          const std::vector<std::string> &titles,
                                          std::function<void(const PlaylistWhereabouts &)> then)
{
    Lookup lookup{rekordboxPath, enginePath, std::string(), std::string(), {},
                  [then = std::move(then)](const PlaylistWhereabouts &where, const PlaylistWhereabouts &) {
                      then(where);
                  }};
    lookup.folderTitles = titles;
    m_lookups.push_back(std::move(lookup));
    runNextLookup();
}

void PlaylistEditController::lookUpByTitles(const QString &rekordboxPath, const QString &enginePath,
                                            const std::vector<std::string> &titles,
                                            std::function<void(const PlaylistWhereabouts &)> then,
                                            std::function<void(const QString &)> refused)
{
    Lookup lookup{rekordboxPath, enginePath, std::string(), std::string(), {},
                  [then = std::move(then)](const PlaylistWhereabouts &where, const PlaylistWhereabouts &) {
                      then(where);
                  }};
    lookup.byTitles = titles;
    lookup.refused = std::move(refused);
    m_lookups.push_back(std::move(lookup));
    runNextLookup();
}

void PlaylistEditController::runNextLookup()
{
    if (m_lookupWatcher.isRunning()) {
        return;
    }
    if (m_lookups.empty()) {
        setBusy(m_replaying);
        return;
    }
    setBusy(true);
    ++m_lookupsStarted;
    const Lookup &next = m_lookups.front();
    m_lookupWatcher.setFuture(QtConcurrent::run(
        [rekordboxPath = next.rekordboxPath, enginePath = next.enginePath, playlist = next.playlist, also = next.also,
         files = next.files, withTracks = next.withTracks, path = next.path, folderTitles = next.folderTitles, withReach = next.withReach, folderReach = next.folderReach, withSmartlists = next.withSmartlists,
         byTitles = next.byTitles, tracksToDelete = next.tracksToDelete]() {
            if (!tracksToDelete.isEmpty()) {
                PlaylistWhereabouts where;
                where.trackDeletes = std::make_shared<const std::vector<TrackDeletePlan>>(
                    planTrackDeletes(rekordboxPath, enginePath, tracksToDelete));
                return std::make_pair(std::move(where), PlaylistWhereabouts{});
            }
            if (!byTitles.empty()) {
                PlaylistWhereabouts where = playlistWhereaboutsByTitles(rekordboxPath, enginePath, byTitles);
                return std::make_pair(std::move(where), PlaylistWhereabouts{});
            }
            if (!folderTitles.empty()) {
                auto contents = std::make_shared<FolderContents>(folderContents(rekordboxPath, enginePath, folderTitles));
                PlaylistWhereabouts where;
                where.onStick = contents->onStick;
                where.unreadable = contents->unreadable;
                where.folder = std::move(contents);
                return std::make_pair(std::move(where), PlaylistWhereabouts{});
            }
            PlaylistWhereabouts where = files.empty()
                ? playlistWhereabouts(rekordboxPath, enginePath, playlist)
                : playlistWhereaboutsOfFiles(rekordboxPath, enginePath, playlist, files);
            if (withTracks) {
                // A delete leaves these libraries alone (deleteReach): what
                // they list there stays listed, so its tracks stay.
                where.tracks =
                    readPlaylistTracks(rekordboxPath, enginePath, playlist, playlistReach(where, path).leftAlone());
            }
            if (withReach) {
                const std::vector<std::string> titles = path ? path->titles() : std::vector<std::string>{};
                if (path && !where.several.isEmpty()) {
                    narrowToTitles(where, playlistWhereaboutsByTitles(rekordboxPath, enginePath, titles), titles);
                }
                where.reach =
                    std::make_shared<const RenameReach>(
                        renameReach(rekordboxPath, enginePath, playlist, also, titles, folderReach));
                for (const QString &library : where.reach->unreadable) {
                    if (!where.unreadable.contains(library)) {
                        where.unreadable << library;
                    }
                }
            }
            if (const auto theirs = where.titles.find(QStringLiteral("engine")); withSmartlists && theirs != where.titles.end()) {
                where.smartlists =
                    infrastructure::engine::engineSmartlistsFiledUnderTitles(enginePath.toStdString(), theirs->second);
            }
            return std::make_pair(std::move(where),
                                  also.empty() ? PlaylistWhereabouts{} : playlistWhereabouts(rekordboxPath, enginePath, also));
        }));
}

void PlaylistEditController::onLookupFinished()
{
    Lookup done = std::move(m_lookups.front());
    m_lookups.pop_front();
    // playlistWhereabouts swallows what the readers throw, so this is for
    // whatever else a worker can raise: said, not rethrown on the GUI
    // thread (see future_result.hpp).
    QString thrown;
    const auto [where, also] = takeResult(m_lookupWatcher, &thrown);
    QStringList unreadable = where.unreadable;
    for (const QString &library : also.unreadable) {
        if (!unreadable.contains(library)) {
            unreadable << library;
        }
    }
    // Wherever `then` does not run, the caller hears why through
    // `refused` too, so what it staged ahead (createFolderHolding's new
    // folder) does not stay behind (#365 review).
    const auto refuse = [this, &done](const QString &why) {
        setErrorMessage(why);
        if (done.refused) {
            done.refused(why);
        }
    };
    if (!thrown.isEmpty()) {
        refuse(QStringLiteral("Could not read the stick's playlists: %1").arg(thrown));
    } else if (!unreadable.isEmpty()) {
        // Not known to lack the playlist: left out, or given it a second
        // time, that library would no longer agree with the others.
        refuse(QStringLiteral("Seabass could not read the playlists of %1 on this stick, so nothing is "
                              "staged. Check the stick (Library Health), then try again.")
                   .arg(spokenNames(unreadable)));
    } else {
        if (attachSession(done.rekordboxPath, done.enginePath)) {
            // The stick may have started a save meanwhile; nothing is
            // staged into a save that is writing.
            done.then(where, also);
        } else {
            // attachSession said why.
            refuse(errorMessage());
        }
    }
    runNextLookup();
    // A kept call's lookup is done (and whatever it queued after it).
    if (m_replaying && m_lookups.empty() && !m_lookupWatcher.isRunning()) {
        settleReplayCall();
        replayNext();
    }
}

void PlaylistEditController::noteApplied(const QString &changeId)
{
    // "addcue:<kind>:<playlist>" or "addcue:<kind>:<playlist>" \x1f "<file>"
    // (PlaylistFileSeparator: a "|" may be in the playlist's name, #329).
    const QStringList parts = changeId.split(QLatin1Char(':'));
    if (parts.size() < 3) {
        return;
    }
    const QString kind = parts.at(1);
    const QString rest = parts.mid(2).join(QLatin1Char(':'));
    // The delete of a playlist's tracks that took none (each is in a
    // playlist by now) is not said as "with its tracks".
    if (kind == QLatin1String("delete-playlist-tracks") && m_session && m_session->lastSkippedIds().contains(changeId)) {
        return;
    }
    // One track (deleteTrack()): in no playlist's sentence. One the save
    // found gone already is said by its summary.
    if (kind == QLatin1String("delete-track")) {
        if (const auto it = m_requests.find(changeId);
            it != m_requests.end() && !(m_session && m_session->lastSkippedIds().contains(changeId))) {
            AppliedTrackDelete applied{it->second.title, it->second.file.toStdString(), {}};
            if (const auto files = m_trackDeletes.find(changeId); files != m_trackDeletes.end() && !files->second.empty()) {
                applied.otherFiles = files->second.begin()->second;
            }
            m_appliedTrackDeletes.push_back(std::move(applied));
        }
        return;
    }
    // A folder's new order (#384): said by the folder, by its titles from
    // the request (the id joins them by PlaylistFileSeparator); the top
    // level is said by an empty name.
    if (kind == QLatin1String("order-playlists")) {
        const auto it = m_requests.find(changeId);
        const QString titles = it != m_requests.end() ? it->second.playlist : rest;
        ++m_appliedKinds[kind];
        m_appliedPlaylists.insert(titles.split(PlaylistFileSeparator, Qt::SkipEmptyParts).join(QLatin1Char('/')));
        return;
    }
    QString playlist = rest.section(PlaylistFileSeparator, 0, 0);
    // A folder's delete is said as one: its playlists and subfolders are
    // counted with it, under the folder's name.
    for (const auto &[folder, ids] : m_folderDeletes) {
        if (std::find(ids.begin(), ids.end(), changeId) == ids.end()) {
            continue;
        }
        if (kind == QLatin1String("delete-playlist")) {
            ++m_appliedKinds[QStringLiteral("delete-playlist-in-folder")];
        } else if (changeId == DeleteFolderChange::idFor(folder.toStdString())) {
            ++m_appliedKinds[kind];
            // Its titles, from the request: the only place a name that
            // holds a "/" is told from a folder's level.
            if (const auto it = m_requests.find(changeId); it != m_requests.end()) {
                QStringList titles = it->second.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
                const QString own = titles.isEmpty() ? QString() : titles.takeLast();
                noteWhere(kind, folder, own, titles.join(PlaylistFileSeparator));
            }
        }
        m_appliedPlaylists.insert(folder);
        return;
    }
    if (kind == QLatin1String("move-playlist-node")) {
        // Moves stack: a later one names the node where an earlier one put
        // it. Followed back to the path it had before this save, it is
        // one playlist moved, however often.
        for (const auto &[to, from] : m_appliedMovedTo) {
            if (within(playlist, to)) {
                playlist = from + playlist.mid(to.size());
                break;
            }
        }
        if (const auto it = m_requests.find(changeId); it != m_requests.end()) {
            QStringList dest = it->second.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
            noteWhere(kind, playlist, it->second.playlist.section(PlaylistFileSeparator, -1), it->second.title);
            dest << it->second.playlist.section(PlaylistFileSeparator, -1);
            m_appliedMovedTo[dest.join(QLatin1Char('/'))] = playlist;
        }
        if (!m_appliedMoveNodes.insert(playlist).second) {
            return;  // counted with its first move
        }
    }
    // An add the save skipped added nothing, so it is no "track added"
    // (#410). One that found the track in the playlist already is said
    // as such, or as the order it wrote on the way; any other skip the
    // save's summary says.
    if (kind == QLatin1String("add-to-playlist") && m_session && m_session->lastSkippedIds().contains(changeId)) {
        if (m_session->lastReorderedIds().contains(changeId)) {
            m_appliedReordered.insert(playlist);
        } else if (m_session->lastFoundDoneIds().contains(changeId)) {
            ++m_appliedAlreadyIn[playlist];
        }
        return;
    }
    // Nor is the removal of a move that was left alone with its add.
    if (kind == QLatin1String("remove-from-playlist") && m_session && m_session->lastSkippedIds().contains(changeId)) {
        if (const auto it = m_requests.find(changeId); it != m_requests.end() && !it->second.moveTo.isEmpty()) {
            return;
        }
    }
    ++m_appliedKinds[kind];
    if (kind == QLatin1String("create-folder")) {
        if (const auto it = m_requests.find(changeId); it != m_requests.end()) {
            noteWhere(kind, playlist, it->second.playlist, it->second.title);
        }
    }
    if (kind == QLatin1String("rename-playlist") || kind == QLatin1String("rename-folder")) {
        for (const Rename &r : m_renames) {
            if (r.id == changeId) {
                m_appliedRenames.push_back(r);
            }
        }
    }
    for (const Rename &r : m_appliedRenames) {
        if (r.gives(playlist)) {
            playlist = r.path + playlist.mid(r.to.size());
        }
    }
    m_appliedPlaylists.insert(playlist);
}

void PlaylistEditController::noteWhere(const QString &kind, const QString &subject, const QString &ownName,
                                       const QString &parentTitles)
{
    // The folders are names joined by PlaylistFileSeparator: a "/" inside
    // a name stays inside it, and only the line's wording joins them.
    const QStringList parents = parentTitles.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
    if (!ownName.isEmpty()) {
        m_appliedWhere[kind + QLatin1Char('\n') + subject] = {ownName, parents.join(QLatin1Char('/'))};
    }
}

QString PlaylistEditController::describeAlreadyIn(const QString &leaving) const
{
    // The adds found done in playlists other than `leaving` (the one the
    // sentence before named): "1 track was already in "Peak"".
    int n = 0;
    QStringList playlists;
    for (const auto &[playlist, count] : m_appliedAlreadyIn) {
        if (playlist != leaving) {
            n += count;
            playlists << playlist;
        }
    }
    if (n == 0) {
        return {};
    }
    const QString tracks = n == 1 ? QStringLiteral("1 track was") : QStringLiteral("%1 tracks were").arg(n);
    return playlists.size() == 1 ? QStringLiteral("%1 already in \"%2\"").arg(tracks, playlists.front())
                                 : QStringLiteral("%1 already in their playlists").arg(tracks);
}

QString PlaylistEditController::describeReordered(const QString &leaving) const
{
    // The playlists other than `leaving` that adds of tracks they held put
    // in the order of the library they were made in.
    QStringList playlists;
    for (const QString &playlist : m_appliedReordered) {
        if (playlist != leaving) {
            playlists << playlist;
        }
    }
    if (playlists.isEmpty()) {
        return {};
    }
    return playlists.size() == 1
               ? QStringLiteral("\"%1\" put in the same order in every library").arg(playlists.front())
               : QStringLiteral("%1 playlists put in the same order in every library").arg(playlists.size());
}

QString PlaylistEditController::describeApplied() const
{
    const QString playlists = describePlaylistsApplied();
    const std::size_t n = m_appliedTrackDeletes.size();
    if (n == 0) {
        return playlists;
    }
    const auto kept = std::count_if(m_appliedTrackDeletes.begin(), m_appliedTrackDeletes.end(), [this](const auto &one) {
        return anyStays(one.otherFiles, [this](const std::string &other) {
            return std::any_of(m_appliedTrackDeletes.begin(), m_appliedTrackDeletes.end(), [&](const auto &gone) {
                return infrastructure::paths::spelledAlike(gone.file, other);
            });
        });
    });
    const QString deleted =
        n > 1 ? QStringLiteral("%1 tracks deleted from the stick, their files stay until you run Free Up Space%2")
                    .arg(QString::number(n), kept > 0 ? QStringLiteral(", %1 of them longer").arg(kept) : QString())
              : QStringLiteral("\"%1\" deleted from the stick, its file stays %2")
                    .arg(m_appliedTrackDeletes.front().title,
                         kept > 0 ? QStringLiteral("for now") : QStringLiteral("until you run Free Up Space"));
    return playlists.isEmpty() ? deleted : playlists + QStringLiteral("; ") + deleted;
}

QString PlaylistEditController::describePlaylistsApplied() const
{
    const auto joined = [](QString said, const QString &more) {
        return more.isEmpty() ? said : said + QStringLiteral("; ") + more;
    };
    if (m_appliedPlaylists.empty() && !m_appliedReordered.empty()) {
        // Nothing added, but an order written on the way.
        return joined(describeReordered(QString()) + QStringLiteral(", nothing added"), describeAlreadyIn(QString()));
    }
    if (m_appliedPlaylists.empty()) {
        // Nothing but adds of tracks the playlists held already.
        int n = 0;
        for (const auto &[playlist, count] : m_appliedAlreadyIn) {
            n += count;
        }
        if (n == 0) {
            return {};
        }
        if (m_appliedAlreadyIn.size() > 1) {
            return QStringLiteral("%1 tracks already in their playlists, nothing added").arg(n);
        }
        const QString playlist = m_appliedAlreadyIn.begin()->first;
        return n == 1 ? QStringLiteral("Already in \"%1\", nothing added").arg(playlist)
                      : QStringLiteral("%1 tracks already in \"%2\", nothing added").arg(n).arg(playlist);
    }
    const auto tracks = [](int n, const char *verb) {
        return QStringLiteral("%1 %2 %3").arg(n).arg(n == 1 ? QStringLiteral("track") : QStringLiteral("tracks"),
                                                    QLatin1String(verb));
    };
    const auto count = [&](const char *kind) {
        const auto it = m_appliedKinds.find(QLatin1String(kind));
        return it == m_appliedKinds.end() ? 0 : it->second;
    };
    // One folder or playlist is told in a sentence about it.
    if (m_appliedPlaylists.size() == 1) {
        const QString subject = *m_appliedPlaylists.begin();
        QString one = describeAppliedOne(subject);
        if (m_appliedReordered.count(subject) > 0) {
            one += QStringLiteral(", put in the same order in every library");
        }
        return joined(joined(one, describeAlreadyIn(subject)), describeReordered(subject));
    }
    // In the order a playlist's life runs, whatever order the save had.
    QStringList parts;
    if (const int n = count("create-playlist")) {
        parts << QStringLiteral("%1 created").arg(n);
    }
    if (const int n = count("rename-playlist")) {
        parts << QStringLiteral("%1 renamed").arg(n);
    }
    if (const int n = count("rename-folder")) {
        parts << (n == 1 ? QStringLiteral("1 folder renamed") : QStringLiteral("%1 folders renamed").arg(n));
    }
    if (const int n = count("create-folder")) {
        parts << (n == 1 ? QStringLiteral("1 folder created") : QStringLiteral("%1 folders created").arg(n));
    }
    if (const int n = count("move-playlist-node")) {
        parts << QStringLiteral("%1 moved").arg(n);
    }
    if (const int n = count("order-playlists")) {
        parts << (n == 1 ? QStringLiteral("1 folder put in the new order")
                         : QStringLiteral("%1 folders put in the new order").arg(n));
    }
    if (const int n = count("delete-folder")) {
        const int inside = count("delete-playlist-in-folder");
        const QString with = inside == 0   ? QString()
                             : inside == 1 ? QStringLiteral(" with 1 playlist")
                                           : QStringLiteral(" with %1 playlists").arg(inside);
        parts << (n == 1 ? QStringLiteral("1 folder deleted") : QStringLiteral("%1 folders deleted").arg(n)) + with;
    }
    if (const int n = count("add-to-playlist")) {
        parts << tracks(n, "added");
    }
    if (const int n = count("move-in-playlist")) {
        parts << tracks(n, "moved");
    }
    if (const int n = count("remove-from-playlist")) {
        parts << tracks(n, "removed");
    }
    if (const int n = count("delete-playlist")) {
        // "With its tracks" when the save took those too; how many went
        // is the save's own count, some may have stayed for a playlist
        // that holds them by now.
        const int withTracks = count("delete-playlist-tracks");
        parts << (withTracks == 0 ? QStringLiteral("%1 deleted").arg(n)
                  : n == 1 ? QStringLiteral("1 deleted with its tracks")
                           : QStringLiteral("%1 deleted, %2 with their tracks").arg(n).arg(withTracks));
    } else if (count("delete-playlist-tracks") > 0) {
        // The tracks alone: their playlist went in a save before this one.
        parts << QStringLiteral("its tracks deleted");
    }
    int other = 0;
    for (const auto &[kind, n] : m_appliedKinds) {
        static const QStringList known{QStringLiteral("create-playlist"), QStringLiteral("rename-playlist"),
                                       QStringLiteral("rename-folder"),
                                       QStringLiteral("add-to-playlist"),
                                       QStringLiteral("move-in-playlist"), QStringLiteral("remove-from-playlist"),
                                       QStringLiteral("delete-playlist"), QStringLiteral("delete-playlist-tracks"),
                                       QStringLiteral("create-folder"), QStringLiteral("move-playlist-node"),
                                       QStringLiteral("delete-folder"), QStringLiteral("delete-playlist-in-folder"),
                                       QStringLiteral("order-playlists")};
        other += known.contains(kind) ? 0 : n;
    }
    if (other > 0) {
        parts << QStringLiteral("%1 %2").arg(other).arg(other == 1 ? QStringLiteral("change") : QStringLiteral("changes"));
    }
    return joined(joined(QStringLiteral("%1 playlists saved: ").arg(m_appliedPlaylists.size())
                             + parts.join(QStringLiteral(", ")),
                         describeAlreadyIn(QString())),
                  describeReordered(QString()));
}

QString PlaylistEditController::describeAppliedOne(const QString &subject) const
{
    const auto count = [&](const char *kind) {
        const auto it = m_appliedKinds.find(QLatin1String(kind));
        return it == m_appliedKinds.end() ? 0 : it->second;
    };
    const auto quoted = [](const QString &name) { return QStringLiteral("\"%1\"").arg(name); };
    // Where a folder was made, deleted from or moved to is known from the
    // titles of the request; a playlist's name is taken whole, as a
    // "/" in it may be its own.
    const auto where = [&](const char *kind) -> std::pair<QString, QString> {
        const auto it = m_appliedWhere.find(QLatin1String(kind) + QLatin1Char('\n') + subject);
        return it == m_appliedWhere.end() ? std::pair<QString, QString>{subject, QString()} : it->second;
    };
    const auto inFolder = [&](const std::pair<QString, QString> &at, const char *word) {
        return at.second.isEmpty() ? QString() : QLatin1String(word) + quoted(at.second);
    };
    const QString leaf = quoted(subject);
    const auto tracks = [](int n, const char *verb) {
        return QStringLiteral("%1 %2 %3").arg(n).arg(n == 1 ? QStringLiteral("track") : QStringLiteral("tracks"),
                                                    QLatin1String(verb));
    };
    // What happened to the folder or playlist itself, in the order a
    // playlist's life runs, whatever order the save had.
    QStringList life;
    // A playlist made and renamed in one save is said by the name it
    // ends with.
    QString renamedTo;
    for (const Rename &r : m_appliedRenames) {
        if (r.from == subject) {
            renamedTo = r.to;
        }
    }
    const bool createdThenRenamed = count("create-playlist") > 0 && !renamedTo.isEmpty();
    if (count("create-playlist") > 0) {
        life << QStringLiteral("Playlist ") + quoted(createdThenRenamed ? renamedTo : subject) + QStringLiteral(" created");
    }
    if (count("rename-playlist") > 0 && !createdThenRenamed) {
        life << leaf + QStringLiteral(" renamed")
                    + (renamedTo.isEmpty() ? QString() : QStringLiteral(" to ") + quoted(renamedTo));
    }
    if (count("rename-folder") > 0) {
        life << QStringLiteral("Folder ") + leaf + QStringLiteral(" renamed")
                    + (renamedTo.isEmpty() ? QString() : QStringLiteral(" to ") + quoted(renamedTo));
    }
    if (count("create-folder") > 0) {
        const auto at = where("create-folder");
        life << QStringLiteral("Folder ") + quoted(at.first) + QStringLiteral(" created") + inFolder(at, " in ");
    }
    if (count("move-playlist-node") > 0) {
        const auto at = where("move-playlist-node");
        life << quoted(at.first) + QStringLiteral(" moved to ")
                    + (at.second.isEmpty() ? QStringLiteral("the top level") : quoted(at.second));
    }
    if (count("order-playlists") > 0) {
        life << (subject.isEmpty() ? QStringLiteral("The top level's playlists put in the new order")
                                   : QStringLiteral("The playlists in ") + leaf + QStringLiteral(" put in the new order"));
    }
    if (count("delete-folder") > 0) {
        const int inside = count("delete-playlist-in-folder");
        const QString with = inside == 0   ? QString()
                             : inside == 1 ? QStringLiteral(", with 1 playlist")
                                           : QStringLiteral(", with %1 playlists").arg(inside);
        const auto at = where("delete-folder");
        life << QStringLiteral("Folder ") + quoted(at.first) + QStringLiteral(" deleted") + inFolder(at, " from ") + with;
    }
    if (count("delete-playlist") > 0) {
        // "With its tracks" when the save took those too.
        life << QStringLiteral("Playlist ") + leaf + QStringLiteral(" deleted")
                    + (count("delete-playlist-tracks") > 0 ? QStringLiteral(" with its tracks") : QString());
    } else if (count("delete-playlist-tracks") > 0) {
        // The tracks alone: their playlist went in a save before this one.
        life << QStringLiteral("The tracks of ") + leaf + QStringLiteral(" deleted");
    }
    // The tracks that came, went or moved: named after the playlist
    // where nothing else is said of it, short beside what is.
    QStringList moves;
    const bool alone = life.isEmpty();
    // Adds of tracks it held already (#410), after the ones that went in.
    const auto alreadyAt = m_appliedAlreadyIn.find(subject);
    const int already = alreadyAt == m_appliedAlreadyIn.end() ? 0 : alreadyAt->second;
    if (const int n = count("add-to-playlist")) {
        moves << tracks(n, "added") + (alone ? QStringLiteral(" to ") + leaf : QString())
                     + (already == 0   ? QString()
                        : already == 1 ? QStringLiteral("; 1 was already in it")
                                       : QStringLiteral("; %1 were already in it").arg(already));
    }
    if (const int n = count("move-in-playlist")) {
        moves << tracks(n, "moved") + (alone ? QStringLiteral(" in ") + leaf : QString());
    }
    if (const int n = count("remove-from-playlist")) {
        moves << tracks(n, "removed") + (alone ? QStringLiteral(" from ") + leaf : QString());
    }
    int other = 0;
    for (const auto &[kind, n] : m_appliedKinds) {
        static const QStringList known{QStringLiteral("create-playlist"), QStringLiteral("rename-playlist"),
                                       QStringLiteral("rename-folder"),
                                       QStringLiteral("add-to-playlist"),
                                       QStringLiteral("move-in-playlist"), QStringLiteral("remove-from-playlist"),
                                       QStringLiteral("delete-playlist"), QStringLiteral("delete-playlist-tracks"),
                                       QStringLiteral("create-folder"), QStringLiteral("move-playlist-node"),
                                       QStringLiteral("delete-folder"), QStringLiteral("delete-playlist-in-folder"),
                                       QStringLiteral("order-playlists")};
        other += known.contains(kind) ? 0 : n;
    }
    if (other > 0) {
        moves << QStringLiteral("%1 %2").arg(other).arg(other == 1 ? QStringLiteral("change") : QStringLiteral("changes"));
        if (alone) {
            moves.last() += QStringLiteral(" to ") + leaf;
        }
    }
    QString said = (life + moves).join(QStringLiteral(", "));
    if (already > 0 && count("add-to-playlist") == 0) {
        said += already == 1 ? QStringLiteral("; 1 track was already in it, nothing added")
                             : QStringLiteral("; %1 tracks were already in it, nothing added").arg(already);
    }
    return said;
}

void PlaylistEditController::setBusy(bool busy)
{
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    if (busy) {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BusyCursor));
    } else {
        QGuiApplication::restoreOverrideCursor();
    }
    emit busyChanged();
}

void PlaylistEditController::unstage(const QString &changeId)
{
    unstageIn(m_session, changeId);
}

QStringList PlaylistEditController::movedOutFor(const QString &addId) const
{
    QStringList removals;
    if (!addId.startsWith(QLatin1String("addcue:add-to-playlist:"))) {
        return removals;
    }
    for (const auto &[id, request] : m_requests) {
        // The file first: it tells nearly all of them apart.
        if (!request.moveTo.isEmpty() && addId.endsWith(request.file) && m_staged.count(id) > 0
            && addId == AddToPlaylistChange::idFor(request.moveTo.toStdString(), request.file.toStdString())) {
            removals << id;
        }
    }
    return removals;
}

void PlaylistEditController::unstageIn(LibraryEditSession *session, const QString &changeId)
{
    if (m_staged.erase(changeId) == 0) {
        return;
    }
    const QStringList ids = QStringList{changeId} + movedOutFor(changeId);
    for (const QString &id : ids) {
        m_staged.erase(id);
    }
    if (session) {
        session->unstageAll(ids);
    }
    forgetUnstagedNewPlaylists();
    ++m_pendingRevision;
    emit pendingChanged();
}

QString PlaylistEditController::takeBackMovesInto(const QString &playlist)
{
    const QStringList names = namesOf(playlist);
    QStringList ids;
    for (const Edit &add : m_additions) {
        if (!names.contains(add.playlist) || m_staged.count(add.id) == 0) {
            continue;
        }
        if (const QStringList out = movedOutFor(add.id); !out.isEmpty()) {
            ids << add.id << out;
        }
    }
    if (ids.isEmpty()) {
        return {};
    }
    for (const QString &id : ids) {
        m_staged.erase(id);
    }
    m_session->unstageAll(ids);
    forgetUnstagedNewPlaylists();
    const QString said = movesStayText(playlist, 1);
    if (m_replaying) {
        for (qsizetype i = 0; i < ids.size(); ++i) {
            m_replayRefusals << said;
        }
    }
    return said;
}

void PlaylistEditController::keepPlaylist(const QString &playlist)
{
    // A playlist deleted with its folder is kept with the folder: the
    // folder's delete would find it still there.
    for (const QString &name : namesOf(playlist)) {
        for (const auto &[folder, ids] : m_folderDeletes) {
            if (within(name, folder)) {
                const QString group = folder;  // keepFolder drops the entry
                keepFolder(group);
                return;
            }
        }
    }
    for (const QString &name : namesOf(playlist)) {
        // Its tracks too, when it was to take them along.
        unstage(DeleteTracksChange::idForPlaylist(name.toStdString()));
        unstage(DeletePlaylistChange::idFor(name.toStdString()));
    }
}

void PlaylistEditController::keepInPlaylist(const QString &playlist, const QString &filePath)
{
    for (const QString &name : namesOf(playlist)) {
        unstage(RemoveFromPlaylistChange::idFor(name.toStdString(), filePath.toStdString()));
    }
}

void PlaylistEditController::keepTracksInPlaylist(const QString &playlist, const QVariantList &tracks)
{
    const PlaylistTracks kept = tracksOf(tracks);
    QStringList ids;
    for (const QString &name : namesOf(playlist)) {
        for (const PlaylistTrack &track : kept) {
            ids << RemoveFromPlaylistChange::idFor(name.toStdString(), track.filePath.toStdString());
        }
    }
    takeBackStaged(ids);
}

bool PlaylistEditController::isPlaylistStaged(const QString &playlist) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        return m_staged.count(DeletePlaylistChange::idFor(name.toStdString())) > 0;
    });
}

bool PlaylistEditController::isRemovalStaged(const QString &playlist, const QString &filePath) const
{
    const QStringList names = namesOf(playlist);
    return std::any_of(names.begin(), names.end(), [&](const QString &name) {
        return m_staged.count(RemoveFromPlaylistChange::idFor(name.toStdString(), filePath.toStdString())) > 0;
    });
}

bool PlaylistEditController::leavesPlaylist(const QString &playlist, const QString &filePath) const
{
    const QStringList names = namesOf(playlist);
    const auto last = [&](const std::vector<Edit> &edits) {
        std::uint64_t sequence = 0;
        for (const Edit &e : edits) {
            if (e.file == filePath && names.contains(e.playlist) && m_staged.count(e.id) > 0 && reachesShown(e)) {
                sequence = std::max(sequence, e.sequence);
            }
        }
        return sequence;
    };
    const std::uint64_t out = last(m_removals);
    return out > 0 && out > last(m_additions);
}

void PlaylistEditController::setErrorMessage(const QString &message, bool trackStays)
{
    // A kept call's refusal is gathered into one report at the end, not
    // shown one by one.
    if (m_replaying) {
        if (!message.isEmpty()) {
            m_replayError = message;
        }
        return;
    }
    if (m_errorMessage != message || m_trackStays != trackStays) {
        m_errorMessage = message;
        m_trackStays = trackStays;
        emit errorMessageChanged();
    }
}

QString PlaylistEditController::stagedLookAlike(const QString &name, bool capitals, const QString &except) const
{
    const application::PlaylistNameMatch wanted =
        capitals ? application::PlaylistNameMatch::SameButCapitals : application::PlaylistNameMatch::Same;
    const auto alike = [&](const QString &staged) {
        return staged != name && staged != except
               && application::comparePlaylistNames(staged.toStdString(), name.toStdString()) == wanted;
    };
    for (const QString &created : m_newPlaylists) {
        if (alike(created)) {
            return capitals ? QStringLiteral("A new playlist \"%1\" waits to be created already: only the capitals "
                                             "differ, so a player lists the two side by side.")
                                  .arg(created)
                            : QStringLiteral("A new playlist \"%1\" waits to be created already: it is the same "
                                             "name with its accents stored another way, so a player would show two "
                                             "that look alike.")
                                  .arg(created);
        }
    }
    for (const Rename &r : m_renames) {
        if (m_staged.count(r.id) > 0 && alike(r.to)) {
            return capitals ? QStringLiteral("\"%1\" is the new name of \"%2\" already: only the capitals differ, "
                                             "so a player lists the two side by side.")
                                  .arg(r.to, r.from)
                            : QStringLiteral("\"%1\" is the new name of \"%2\" already: it is the same name with its "
                                             "accents stored another way, so a player would show two that look "
                                             "alike.")
                                  .arg(r.to, r.from);
        }
    }
    return {};
}

void PlaylistEditController::notifyLookAlike(const QString &message)
{
    if (!m_replaying) {
        emit stagedBesideLookAlike(message);
    }
}

void PlaylistEditController::notify(const QString &message)
{
    // Kept calls are made again as they were staged: told once, then.
    if (!m_replaying) {
        emit stagedWithNote(message);
    }
}

QString PlaylistEditController::shownForEdit() const
{
    return m_replaying ? m_replayCurrent.shown : m_libraryShown;
}

void PlaylistEditController::record(const QString &changeId, StagedEditRequest request)
{
    m_requests[changeId] = std::move(request);
}

QString PlaylistEditController::libraryIdFor(const QString &rekordboxPath, const QString &enginePath) const
{
    return EditSessionRegistry::instance()->libraryIdForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath);
}

QString PlaylistEditController::mountPointFor(const QString &rekordboxPath, const QString &enginePath) const
{
    return EditSessionRegistry::instance()->mountPointForPath(rekordboxPath.isEmpty() ? enginePath : rekordboxPath);
}

void PlaylistEditController::writeSnapshot()
{
    // Written once the kept calls are all made, not call by call: a crash
    // halfway through would leave half the batch.
    if (m_replaying || !m_session) {
        return;
    }
    std::erase_if(m_requests, [this](const auto &r) { return m_staged.count(r.first) == 0; });
    StagedEdits edits;
    edits.libraryId = m_session->libraryId();
    // In the order Save applies them, which is the order they were asked
    // for: a rename before the edits asked for under its new name.
    for (const QString &id : m_session->pendingIds()) {
        if (const auto it = m_requests.find(id); it != m_requests.end()) {
            edits.requests.push_back(it->second);
        }
    }
    if (edits.requests.empty()) {
        if (m_ownsSnapshot) {
            m_store.remove(m_snapshotLibraryId);
            m_ownsSnapshot = false;
        }
        m_toldNotKept.remove(edits.libraryId);
        return;
    }
    edits.stickLabel = m_session->stickLabel();
    edits.savedAtUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    edits.appVersion = QString::fromLatin1(version::Number);
    const QString mountPoint = mountPointFor(m_session->rekordboxPath(), m_session->enginePath());
    // Edits this page neither wrote nor offered are not replaced: the file
    // may not have been readable when the page asked for them (#415).
    const bool notOurs = !m_mayReplace.contains(edits.libraryId)
        && m_store.read(edits.libraryId, mountPoint).has_value();
    if (notOurs || !m_store.write(edits, mountPoint)) {
        qWarning("Could not keep the staged playlist edits in %s", qPrintable(m_store.pathFor(edits.libraryId)));
        // Said once: the edits are safe only once they are saved.
        if (!m_toldNotKept.contains(edits.libraryId)) {
            m_toldNotKept.insert(edits.libraryId);
            emit stagedEditsNotKept(m_store.pathFor(edits.libraryId));
        }
        return;  // not ours to remove later
    }
    m_toldNotKept.remove(edits.libraryId);
    m_mayReplace.insert(edits.libraryId);
    m_ownsSnapshot = true;
    m_snapshotLibraryId = edits.libraryId;
}

QVariantMap PlaylistEditController::leftOverEdits(const QString &rekordboxPath, const QString &enginePath)
{
    const auto edits = m_store.read(libraryIdFor(rekordboxPath, enginePath), mountPointFor(rekordboxPath, enginePath));
    if (!edits) {
        return {};
    }
    m_mayReplace.insert(edits->libraryId);
    return {{QStringLiteral("count"), static_cast<int>(edits->requests.size())},
            {QStringLiteral("stickLabel"), edits->stickLabel},
            {QStringLiteral("savedAtUtc"), edits->savedAtUtc}};
}

QString PlaylistEditController::leftOverEditsFile(const QString &rekordboxPath, const QString &enginePath)
{
    const QString id = libraryIdFor(rekordboxPath, enginePath);
    return id.isEmpty() ? QString() : m_store.pathFor(id);
}

void PlaylistEditController::discardLeftOverEdits(const QString &rekordboxPath, const QString &enginePath)
{
    m_store.remove(libraryIdFor(rekordboxPath, enginePath));
}

bool PlaylistEditController::keepLeftOverEdits(const QString &rekordboxPath, const QString &enginePath)
{
    if (m_replaying) {
        return false;
    }
    setErrorMessage({});
    const QString id = libraryIdFor(rekordboxPath, enginePath);
    const auto edits = m_store.read(id, mountPointFor(rekordboxPath, enginePath));
    if (!edits || !attachSession(rekordboxPath, enginePath)) {
        return false;
    }
    // Into a clean session only: another page's batch would refuse them
    // one by one, and this one's would be mixed into it.
    if (m_session->dirty()) {
        setErrorMessage(QStringLiteral("Other edits are staged for this stick. Save or discard them first."));
        return false;
    }
    m_mayReplace.insert(id);
    m_ownsSnapshot = true;
    m_snapshotLibraryId = id;
    m_replay.assign(edits->requests.begin(), edits->requests.end());
    m_replayMoves.clear();
    m_replayTotal = static_cast<int>(m_replay.size());
    m_replayRefusals.clear();
    joinKeptMoves();
    m_replayRekordboxPath = rekordboxPath;
    m_replayEnginePath = enginePath;
    m_replaying = true;
    setBusy(true);
    replayNext();
    return true;
}

void PlaylistEditController::joinKeptMoves()
{
    m_replayOuts.clear();
    m_replayOut.reset();
    const auto isAdd = [](const StagedEditRequest &r) {
        return r.kind == QLatin1String("add") || r.kind == QLatin1String("add-where-missing");
    };
    // The removal may be made where its add is: nothing between the two
    // depends on the playlist it is taken out of, but other removals.
    const auto movable = [&](std::size_t a, std::size_t b, const QString &playlist) {
        for (std::size_t i = std::min(a, b) + 1; i < std::max(a, b); ++i) {
            const StagedEditRequest &r = m_replay[i];
            const bool ofTracks = isAdd(r) || r.kind == QLatin1String("move") || r.kind == QLatin1String("create")
                                  || r.kind == QLatin1String("create-where-missing");
            if (r.kind != QLatin1String("remove") && (!ofTracks || r.playlist == playlist)) {
                return false;
            }
        }
        return true;
    };
    // Looked up by file: a batch may hold thousands.
    std::multimap<QString, std::size_t> adds;
    for (std::size_t i = 0; i < m_replay.size(); ++i) {
        if (isAdd(m_replay[i])) {
            adds.emplace(m_replay[i].file, i);
        }
    }
    std::deque<StagedEditRequest> calls;
    std::vector<StagedEditRequest> notKnown;
    for (std::size_t i = 0; i < m_replay.size(); ++i) {
        const StagedEditRequest &r = m_replay[i];
        if (r.kind != QLatin1String("remove") || (r.moveKnown && r.moveTo.isEmpty())) {
            calls.push_back(r);
            continue;
        }
        const auto [first, last] = adds.equal_range(r.file);
        const auto add = std::find_if(first, last, [&](const auto &entry) {
            const QString &into = m_replay[entry.second].playlist;
            return r.moveKnown ? into == r.moveTo : into != r.playlist;
        });
        if (!r.moveKnown) {
            // Kept by an older build. Without an add of the track to
            // another playlist it was only taken out.
            if (add == last) {
                calls.push_back(r);
            } else {
                notKnown.push_back(r);
            }
            continue;
        }
        if (add != last && movable(add->second, i, r.playlist)
            && m_replayOuts.emplace(std::pair<QString, QString>{r.moveTo, r.file}, r).second) {
            continue;
        }
        m_replayRefusals << QStringLiteral("\"%1\" was not taken out of \"%2\": Seabass cannot tell which other edit "
                                           "its move to \"%3\" belongs with. Take it out again if it should go.")
                                .arg(r.title, r.playlist, r.moveTo);
    }
    if (!notKnown.empty()) {
        const StagedEditRequest &first = notKnown.front();
        const QString said = notKnown.size() == 1
            ? QStringLiteral("\"%1\" was not taken out of \"%2\": an older Seabass kept this edit and did not note "
                             "whether the track was moved from there. Take it out again if it should go.")
                  .arg(first.title, first.playlist)
            : QStringLiteral("%1 tracks were not taken out of their playlists, the first of them \"%2\" out of \"%3\": "
                             "an older Seabass kept these edits and did not note whether the tracks were moved from "
                             "there. Take them out again if they should go.")
                  .arg(QString::number(notKnown.size()), first.title, first.playlist);
        // Each counts, and it is said once.
        for (std::size_t i = 0; i < notKnown.size(); ++i) {
            m_replayRefusals << said;
        }
    }
    m_replay = std::move(calls);
}

std::optional<StagedEditRequest> PlaylistEditController::keptOutOf(const StagedEditRequest &add) const
{
    if (add.kind != QLatin1String("add") && add.kind != QLatin1String("add-where-missing")) {
        return std::nullopt;
    }
    const auto it = m_replayOuts.find({add.playlist, add.file});
    return it == m_replayOuts.end() ? std::nullopt : std::optional<StagedEditRequest>(it->second);
}

bool PlaylistEditController::issue(const StagedEditRequest &r)
{
    const QString &rb = m_replayRekordboxPath;
    const QString &en = m_replayEnginePath;
    const QStringList titles = r.titles.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
    if (r.kind == QLatin1String("create")) {
        return createPlaylist(rb, en, r.playlist);
    }
    if (r.kind == QLatin1String("create-where-missing")) {
        return createPlaylistWhereMissing(rb, en, r.playlist);
    }
    if (r.kind == QLatin1String("delete")) {
        return deletePlaylist(rb, en, r.playlist, r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts));
    }
    if (r.kind == QLatin1String("deleteWithTracks")) {
        return deletePlaylistWithTracks(rb, en, r.playlist, r.toIndex,
                                        r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts),
                                        r.titles.split(FolderEntriesSeparator, Qt::SkipEmptyParts));
    }
    if (r.kind == QLatin1String("deleteTrack")) {
        std::vector<TrackToDelete> kept;
        for (const StagedEditRequest &one : m_replayCall) {
            kept.push_back({{one.file, one.title}, one.titles.split(FolderEntriesSeparator, Qt::SkipEmptyParts)});
        }
        return requestTrackDeletes(rb, en, kept);
    }
    // A move, when a removal is kept with it.
    const QString moveFrom = m_replayOut ? m_replayOut->playlist : QString();
    const QStringList moveFromTitles =
        m_replayOut ? m_replayOut->titles.split(PlaylistFileSeparator, Qt::SkipEmptyParts) : QStringList();
    if (r.kind == QLatin1String("add")) {
        return requestAdd(rb, en, r.playlist, keptTracks(), moveFrom, titles, moveFromTitles);
    }
    if (r.kind == QLatin1String("add-where-missing")) {
        return requestAddWhereMissing(rb, en, r.playlist, keptTracks(), moveFrom, moveFromTitles);
    }
    if (r.kind == QLatin1String("remove")) {
        return requestRemoval(rb, en, r.playlist, keptTracks(), titles);
    }
    if (r.kind == QLatin1String("move")) {
        return requestMoves(rb, en, r.playlist, keptTracks(), titles);
    }
    if (r.kind == QLatin1String("rename")) {
        return renamePlaylist(rb, en, r.playlist, r.newName, r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts));
    }
    if (r.kind == QLatin1String("rename-folder")) {
        return renameFolder(rb, en, r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts), r.newName);
    }
    if (r.kind == QLatin1String("move-playlist")) {
        return movePlaylist(rb, en, r.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts),
                            r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts), r.newName);
    }
    if (r.kind == QLatin1String("create-folder")) {
        return createFolder(rb, en, r.playlist, r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts));
    }
    if (r.kind == QLatin1String("order-playlists")) {
        const QStringList folder = r.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
        const QStringList order = r.title.split(PlaylistFileSeparator, Qt::SkipEmptyParts);
        if (!r.anyway || r.titles.isEmpty()) {
            return reorderPlaylists(rb, en, folder, order, r.newName);
        }
        // One drop with a move (movePlaylistInOrder): both are kept or
        // neither, as when the drop was made.
        const QStringList moved = titles;
        const QString dragged = moved.isEmpty() ? r.newName : moved.back();
        const QString into = folder.isEmpty() ? QStringLiteral("the top level")
                                              : QStringLiteral("\"%1\"").arg(folder.join(QLatin1Char('/')));
        const auto it = m_replayMoves.find(r.titles);
        if (it == m_replayMoves.end() || m_staged.count(it->second) == 0) {
            m_replayError = QStringLiteral("The new order of %1 could not be kept: it was one drop with moving \"%2\" "
                                           "there, and that move was not kept. Drag \"%2\" again.")
                                .arg(into, dragged);
            return false;
        }
        const QString moveId = it->second;
        QPointer<LibraryEditSession> stagedIn = m_session;
        return reorderPlaylistsWithRefusal(
            rb, en, folder, order, r.newName,
            [this, moveId, stagedIn, dragged, into](const QString &) {
                // The order's own reason is this call's refusal; the move
                // it takes back is said, and counted, as one more.
                unstageIn(stagedIn, moveId);
                m_replayRefusals << QStringLiteral("Moving \"%1\" into %2 was one drop with the new order of %2, "
                                                   "so it is not kept either. Drag \"%1\" again.")
                                        .arg(dragged, into);
            },
            moved);
    }
    if (r.kind == QLatin1String("delete-folder")) {
        return deleteFolder(rb, en, r.playlist.split(PlaylistFileSeparator, Qt::SkipEmptyParts),
                            r.title.split(FolderEntriesSeparator, Qt::SkipEmptyParts));
    }
    m_replayError = QStringLiteral("Seabass does not know the edit \"%1\".").arg(r.kind);
    return false;
}

PlaylistEditController::PlaylistTracks PlaylistEditController::keptTracks() const
{
    PlaylistTracks tracks;
    for (const StagedEditRequest &r : m_replayCall) {
        tracks.push_back({r.file, r.title, r.toIndex, r.anyway});
    }
    return tracks;
}

void PlaylistEditController::replayNext()
{
    // Moved out of the same playlist, or none of them moved.
    const auto sameSource = [](const std::optional<StagedEditRequest> &a, const std::optional<StagedEditRequest> &b) {
        return a && b ? a->playlist == b->playlist && a->titles == b->titles && a->shown == b->shown
                      : a.has_value() == b.has_value();
    };
    // Edits one lookup answers for all: of the tracks of one playlist, all
    // in, all out or all moved in it, asked for from the same library.
    const auto together = [&, this](const StagedEditRequest &a, const StagedEditRequest &b) {
        if (a.kind == QLatin1String("deleteTrack")) {
            return b.kind == a.kind && !a.file.isEmpty() && !b.file.isEmpty();
        }
        static const QStringList kinds{QStringLiteral("add"), QStringLiteral("add-where-missing"),
                                       QStringLiteral("remove"), QStringLiteral("move")};
        return kinds.contains(a.kind) && a.kind == b.kind && a.playlist == b.playlist && a.titles == b.titles
               && a.shown == b.shown && !a.file.isEmpty() && !b.file.isEmpty() && sameSource(keptOutOf(a), keptOutOf(b));
    };
    while (!m_replay.empty()) {
        m_replayCurrent = m_replay.front();
        m_replayCall.clear();
        do {
            m_replayCall.push_back(m_replay.front());
            m_replay.pop_front();
        } while (!m_replay.empty() && together(m_replayCurrent, m_replay.front()));
        m_replayCallRefused = 0;
        m_replayOut = keptOutOf(m_replayCurrent);
        m_replayError.clear();
        m_replayRevision = m_pendingRevision;
        m_replayWaiting = asksWaiting();
        m_replayNothingNeeded = false;
        const bool accepted = issue(m_replayCurrent);
        if (accepted && (!m_lookups.empty() || m_lookupWatcher.isRunning())) {
            return;  // onLookupFinished settles it and comes back here
        }
        if (!accepted) {
            refuseKept(m_replayCall.size() - m_replayCallRefused);
        }
        settleReplayCall();
    }
    m_replaying = false;
    m_replayOut.reset();
    m_replayOuts.clear();
    setBusy(!m_lookups.empty());
    writeSnapshot();
    const int refused = static_cast<int>(m_replayRefusals.size());
    if (refused > 0) {
        // One reason for many tracks is said once.
        QStringList reasons = m_replayRefusals;
        reasons.removeDuplicates();
        setErrorMessage(QStringLiteral("%1 of %2 %3 could not be kept: %4")
                            .arg(refused)
                            .arg(m_replayTotal)
                            .arg(m_replayTotal == 1 ? QStringLiteral("edit") : QStringLiteral("edits"),
                                 reasons.join(QLatin1Char(' '))));
    }
    emit leftOverEditsKept(m_replayTotal - refused, m_replayTotal, m_replayRefusals);
}

void PlaylistEditController::settleReplayCall()
{
    // Kept when it staged something, or asked the page (an add that now
    // finds a library without the track, and was never confirmed).
    if (m_replayCallRefused < m_replayCall.size()
        && (!m_replayError.isEmpty()
            || (m_pendingRevision == m_replayRevision && asksWaiting() <= m_replayWaiting && !m_replayNothingNeeded))) {
        refuseKept(m_replayCall.size() - m_replayCallRefused);
    }
    m_replayError.clear();
}

void PlaylistEditController::refuseKept(std::size_t edits)
{
    if (!m_replaying) {
        return;
    }
    const QString why = m_replayError.isEmpty()
        ? QStringLiteral("An edit of \"%1\" could not be staged again.").arg(m_replayCurrent.playlist)
        : m_replayError;
    for (std::size_t i = 0; i < edits; ++i) {
        refuseKeptEdit(why);
    }
    m_replayError.clear();
}

void PlaylistEditController::refuseKeptEdit(const QString &why)
{
    ++m_replayCallRefused;
    m_replayRefusals << why;
    if (m_replayOut) {
        m_replayRefusals << QStringLiteral("So what was to move from \"%1\" stays there.").arg(m_replayOut->playlist);
    }
}

}  // namespace seabass::gui
