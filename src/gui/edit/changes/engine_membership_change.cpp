// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/engine_membership_change.hpp"

#include <algorithm>
#include <cstdint>
#include <set>

#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"

namespace seabass::gui
{

EngineMembershipChange::EngineMembershipChange(QString enginePath, std::string playlistPath, std::vector<Add> adds,
                                               std::vector<Remove> removes, int itemCountHint,
                                               std::vector<std::string> playlistTitles)
    : m_enginePath(std::move(enginePath)), m_playlist(std::move(playlistPath)), m_adds(std::move(adds)),
      m_removes(std::move(removes)), m_itemCountHint(itemCountHint), m_playlistTitles(std::move(playlistTitles))
{
}

QString EngineMembershipChange::idFor(const std::string &playlistPath)
{
    return rekordboxExportSyncOwner() + QStringLiteral(":engine-membership:") + QString::fromStdString(playlistPath);
}

QString EngineMembershipChange::id() const
{
    return idFor(m_playlist);
}

QString EngineMembershipChange::owner() const
{
    return rekordboxExportSyncOwner();
}

QString EngineMembershipChange::description() const
{
    QStringList parts;
    if (!m_adds.empty()) {
        parts << (m_adds.size() == 1 ? QStringLiteral("1 track to add")
                                     : QStringLiteral("%1 tracks to add").arg(m_adds.size()));
    }
    if (!m_removes.empty()) {
        parts << (m_removes.size() == 1 ? QStringLiteral("1 track to take out")
                                        : QStringLiteral("%1 tracks to take out").arg(m_removes.size()));
    }
    return QStringLiteral("Update the playlist %1 in Engine (%2)")
        .arg(quotedPath(m_playlist), parts.isEmpty() ? QStringLiteral("nothing to change") : parts.join(QStringLiteral(", ")));
}

QString EngineMembershipChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString EngineMembershipChange::unit() const
{
    return QStringLiteral("playlists");
}

QString EngineMembershipChange::verb() const
{
    return QStringLiteral("updated");
}

QStringList EngineMembershipChange::formatsTouched() const
{
    return {QStringLiteral("engine")};
}

std::vector<BackupTarget> EngineMembershipChange::filesToBackup(SaveContext &) const
{
    if (!engineRowWriteRefusal(m_enginePath).isEmpty()) {
        return {};
    }
    return {{FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()),
             rekordboxExportSyncOwner().toStdString()}};
}

std::vector<bool> EngineMembershipChange::removesOfLeftOutAdds(
    const std::vector<Add> &adds, const std::vector<bool> &addLeftOut, const std::vector<Remove> &removes,
    std::vector<bool> &addMoved, const std::function<std::string(const std::string &)> &keyOf)
{
    addMoved.assign(adds.size(), false);
    std::vector<bool> kept(removes.size(), false);
    // The adds left out, each with its file's key: usually none, and then
    // no key is asked (a reorder of thousands asked millions).
    std::vector<std::pair<std::size_t, std::string>> leftOut;
    for (std::size_t i = 0; i < adds.size() && i < addLeftOut.size(); ++i) {
        if (addLeftOut[i]) {
            leftOut.emplace_back(i, keyOf(adds[i].filePath));
        }
    }
    if (leftOut.empty()) {
        return kept;
    }
    for (std::size_t k = 0; k < removes.size(); ++k) {
        const Remove &r = removes[k];
        const std::string fileKey = keyOf(r.filePath);
        for (const auto &[i, addKey] : leftOut) {
            if ((!r.itemKey.empty() && r.itemKey == adds[i].itemKey) || fileKey == addKey) {
                addMoved[i] = true;
                kept[k] = true;
            }
        }
    }
    return kept;
}

ChangeOutcome EngineMembershipChange::apply(SaveContext &ctx)
{
    m_added = 0;
    m_removed = 0;
    m_alreadyDone = 0;
    m_leftAlone = 0;
    m_itemKeysLeftAlone.clear();
    if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
        return ChangeOutcome::failure(refusal);
    }
    const std::string label = rekordboxExportSyncOwner().toStdString();
    try {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, label);
        const std::string root = session.writeRoot();
        // The save's rekordbox library, whose rows also tell two tracks of
        // almost one name apart (learnTwoTracks()).
        const std::string pioneer = ctx.rekordboxPath().toStdString();
        // The playlist is found once, before any write, and written by its
        // id from then on (#324). The titles, when they spell the path,
        // tell two playlists that spell one path apart; without them a
        // path two playlists spell stays ambiguous.
        std::string spelled;
        for (size_t i = 0; i < m_playlistTitles.size(); ++i) {
            spelled += (i ? "/" : "") + m_playlistTitles[i];
        }
        std::vector<std::int64_t> found;
        if (!m_playlistTitles.empty() && spelled == m_playlist) {
            try {
                found.push_back(infrastructure::engine::resolveEnginePlaylistId(root, m_playlistTitles));
            } catch (const std::runtime_error &error) {
                // Not the path's other spelling: that could be another
                // playlist than the one these titles meant. The library's
                // own text says which case it is: none, or two titled so.
                return ChangeOutcome::failure(
                    QStringLiteral("Engine has no single playlist with the titles %1 to update (%2). It may have been "
                                   "renamed or moved since it was read. Open Sync after rekordbox Export again, "
                                   "then try again.")
                        .arg(quotedPath(m_playlist), QString::fromStdString(error.what())));
            }
        } else {
            found = djsEnginePlaylistsAtPath(session, m_playlist);
        }
        if (found.empty()) {
            return ChangeOutcome::failure(
                QStringLiteral("Engine has no playlist %1 to update.").arg(quotedPath(m_playlist)));
        }
        if (found.size() > 1) {
            return ChangeOutcome::failure(QStringLiteral("Engine has %1 playlists named %2; not guessing which to update.")
                                              .arg(found.size())
                                              .arg(quotedPath(m_playlist)));
        }
        const std::int64_t listId =
            infrastructure::engine::withoutTagLists(session.realRoot(), root, found, m_playlist).front();
        // The one row of a file, nothing when it has none, a failure
        // message when it has more. Asked (#488): a row in another spelling
        // only where the stick says it is the file's, with what every
        // library shows of two tracks of almost one name learnt first;
        // `notTold` says when one was left out because it cannot say.
        QString ambiguity;
        // An entry left as it is, with the summary's note and its key.
        // `moved`: the add of a move, whose entry stays where it was.
        const auto leaveOut = [&](const std::string &title, const std::string &itemKey, bool add, bool moved = false) {
            ++m_leftAlone;
            if (!itemKey.empty()) {
                m_itemKeysLeftAlone.push_back(itemKey);
            }
            const QString note = (moved ? QStringLiteral("\"%1\" was not moved in %2 in Engine: %3.")
                                      : add ? QStringLiteral("\"%1\" was not put into %2 in Engine: %3.")
                                            : QStringLiteral("\"%1\" was not taken out of %2 in Engine: %3."))
                                     .arg(QString::fromStdString(title), quotedPath(m_playlist),
                                          QString::fromStdString(rowNotToldReason({"engine"}, QStringLiteral("sync again"))));
            if (!ctx.summaryNotes().contains(note)) {
                ctx.addSummaryNote(note);
            }
            ctx.log().record(label + ": \"" + title + "\" left " + (add ? "out of" : "in") + " \"" + m_playlist
                             + "\": the stick does not tell which file its Engine row means");
        };
        bool notTold = false;
        const auto onlyRow = [&](const std::string &file) -> std::optional<std::int64_t> {
            learnTwoTracks(ctx, pioneer, m_enginePath.toStdString(), file);
            auto &ask = askWhoseRow(ctx);
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            const auto ids = sharedEngineTrackFiles(ctx, session).idsForFile(file, spellings, &ask);
            notTold = ask.unsure;
            if (ids.size() > 1) {
                ambiguity = QStringLiteral("Engine has %1 rows for %2; Clean Up can merge them first.")
                                .arg(ids.size())
                                .arg(QString::fromStdString(file));
                return std::nullopt;
            }
            return ids.empty() ? std::nullopt : std::optional(ids.front());
        };

        // The adds are asked first (#488 S1): a move or a swap is a remove
        // and an add of one entry, and the remove of an entry whose add is
        // left out stays undone with it, so the entry is never lost.
        std::vector<std::optional<std::int64_t>> addRows;
        std::vector<bool> addLeftOut;
        std::vector<bool> addMoved;  // left out, and the remove of its entry with it
        for (const Add &a : m_adds) {
            // rekordbox's file where it is another spelling of the paired
            // row's: whose row that is is what the stick is asked.
            const bool askRekordbox = !a.rekordboxFilePath.empty() && a.rekordboxFilePath != a.filePath
                && application::normalizedPathKey(a.rekordboxFilePath) == application::normalizedPathKey(a.filePath);
            addRows.push_back(onlyRow(askRekordbox ? a.rekordboxFilePath : a.filePath));
            if (!ambiguity.isEmpty()) {
                return ChangeOutcome::failure(ambiguity);
            }
            addLeftOut.push_back(!addRows.back() && notTold);
        }
        // A remove of the entry of an add left out stays undone with it,
        // and the add is said as a move.
        const std::vector<bool> removeKept = removesOfLeftOutAdds(
            m_adds, addLeftOut, m_removes, addMoved,
            [](const std::string &path) { return application::normalizedPathKey(path); });

        for (std::size_t k = 0; k < m_removes.size(); ++k) {
            const Remove &r = m_removes[k];
            if (removeKept[k]) {
                ctx.log().record(label + ": \"" + r.title + "\" stays in \"" + m_playlist
                                 + "\": the entry that was to take its place is left out");
                continue;
            }
            const auto id = engineId(r.engineSourceId);
            if (!id) {
                return ChangeOutcome::failure(QStringLiteral("\"%1\" is not an Engine track id.")
                                                  .arg(QString::fromStdString(r.engineSourceId)));
            }
            learnTwoTracks(ctx, pioneer, m_enginePath.toStdString(), r.filePath);
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            auto &ask = askWhoseRow(ctx);
            const auto rows = sharedEngineTrackFiles(ctx, session).idsForFile(r.filePath, spellings, &ask);
            if (rows.empty() && ask.unsure) {
                // Its row may be another file's: it stays, said so (#488 S3).
                leaveOut(r.title, r.itemKey, false);
                continue;
            }
            if (rows.empty()) {
                ++m_alreadyDone;
                ctx.log().record(label + ": \"" + r.title + "\" has no Engine row any more; nothing to take out of \""
                                 + m_playlist + "\"");
                continue;
            }
            if (std::find(rows.begin(), rows.end(), *id) == rows.end()) {
                return ChangeOutcome::failure(
                    QStringLiteral("Engine track %1 no longer names %2; the library changed since it was read.")
                        .arg(*id)
                        .arg(QString::fromStdString(r.filePath)));
            }
            if (infrastructure::engine::removeFromEnginePlaylistById(root, listId, *id)) {
                ++m_removed;
            } else {
                ++m_alreadyDone;
            }
        }

        for (std::size_t i = 0; i < m_adds.size(); ++i) {
            const Add &a = m_adds[i];
            const auto &id = addRows[i];
            if (addLeftOut[i]) {
                // Its only row may be another file's: the track is left
                // out of the playlist, the rest goes on, the summary says why.
                leaveOut(a.title, a.itemKey, true, addMoved[i]);
                continue;
            }
            if (!id) {
                return ChangeOutcome::failure(
                    QStringLiteral("Engine has no row for %1 to put into %2; its track has to be added first.")
                        .arg(QString::fromStdString(a.filePath), quotedPath(m_playlist)));
            }
            bool added = false;
            if (!a.afterFilePath) {
                added = infrastructure::engine::insertAtStartOfEnginePlaylistById(root, listId, *id);
            } else {
                // A missing anchor (no row for its file, or a row not in
                // the playlist) appends: insertIntoEnginePlaylistById does
                // the second itself. A row the stick cannot tell to be the
                // anchor's is no anchor (#488).
                const auto anchor = onlyRow(*a.afterFilePath);
                if (!ambiguity.isEmpty()) {
                    return ChangeOutcome::failure(ambiguity);
                }
                added = infrastructure::engine::insertIntoEnginePlaylistById(root, listId, *id, anchor);
            }
            if (added) {
                ++m_added;
            } else {
                ++m_alreadyDone;
            }
        }
    } catch (const infrastructure::engine::LeadsToTagLists &e) {
        return leftForTagLists(ctx, e, label);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    ctx.log().record(label + ": \"" + m_playlist + "\" in Engine: " + std::to_string(m_added) + " entr(ies) added, "
                     + std::to_string(m_removed) + " taken out, " + std::to_string(m_alreadyDone)
                     + " already as asked, " + std::to_string(m_leftAlone) + " left alone");
    if (m_added + m_removed == 0) {
        return m_leftAlone > 0 ? ChangeOutcome::leaveAlone() : ChangeOutcome::skip();
    }
    // Some written, some left alone: success, and the left-out ones are
    // reported by their keys, so the record keeps them as not done.
    // Counted once the whole change has landed; a rolled-back one is not.
    if (auto *session = existingFormatWriteSession(ctx, "engine", m_enginePath.toStdString())) {
        session->noteItemApplied();
    }
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
