// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/engine_playlist_changes.hpp"

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_playlists.hpp"

namespace seabass::gui
{

namespace
{

std::vector<BackupTarget> engineDatabaseTarget(const QString &enginePath)
{
    if (!engineRowWriteRefusal(enginePath).isEmpty()) {
        return {};
    }
    std::vector<BackupTarget> targets = {{FormatWriteSession::databaseFileFor("engine", enginePath.toStdString()),
                                         rekordboxExportSyncOwner().toStdString()}};
    // The folder-marks side store, which a create that makes folder levels
    // in Engine also writes: backed up with the database, and an absent
    // file noted absent, so Undo Last Save removes what the save created.
    for (auto &target : engineFolderMarksBackupTargets(enginePath, rekordboxExportSyncOwner().toStdString().c_str())) {
        targets.push_back(std::move(target));
    }
    return targets;
}

// `titles`, or `path` as the one title it is when it holds no "/"; empty
// when it does and nobody said which titles it joins (#324).
std::vector<std::string> titlesOrOne(const std::string &path, std::vector<std::string> titles)
{
    if (titles.empty() && !path.empty() && path.find('/') == std::string::npos) {  // path-ok: asks whether it is one title
        titles.push_back(path);
    }
    return titles;
}

QString titlesUnknown(const std::string &path)
{
    return QStringLiteral("Seabass does not know which folders %1 lies in, so nothing was written. Open Sync "
                          "after rekordbox Export again, then try again.")
        .arg(quotedPath(path));
}

}  // namespace

CreateEnginePlaylistChange::CreateEnginePlaylistChange(QString enginePath, std::string path, int itemCountHint,
                                                       std::vector<std::string> titles)
    : m_enginePath(std::move(enginePath))
    , m_path(std::move(path))
    , m_titles(titlesOrOne(m_path, std::move(titles)))
    , m_itemCountHint(itemCountHint)
{
}

QString CreateEnginePlaylistChange::idFor(const std::string &path)
{
    return rekordboxExportSyncOwner() + QStringLiteral(":engine-playlist-create:") + QString::fromStdString(path);
}

QString CreateEnginePlaylistChange::id() const
{
    return idFor(m_path);
}

QString CreateEnginePlaylistChange::owner() const
{
    return rekordboxExportSyncOwner();
}

QString CreateEnginePlaylistChange::description() const
{
    return QStringLiteral("Create the playlist %1 in Engine").arg(quotedPath(m_path));
}

QString CreateEnginePlaylistChange::subject() const
{
    return QString::fromStdString(m_path);
}

QString CreateEnginePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString CreateEnginePlaylistChange::verb() const
{
    return QStringLiteral("created");
}

QStringList CreateEnginePlaylistChange::formatsTouched() const
{
    return {QStringLiteral("engine")};
}

std::vector<BackupTarget> CreateEnginePlaylistChange::filesToBackup(SaveContext &) const
{
    return engineDatabaseTarget(m_enginePath);
}

ChangeOutcome CreateEnginePlaylistChange::apply(SaveContext &ctx)
{
    if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
        return ChangeOutcome::failure(refusal);
    }
    const std::string label = rekordboxExportSyncOwner().toStdString();
    try {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, label);
        const std::string root = session.writeRoot();
        // Only a path is known for "is anything there already?": the answer
        // is wanted for every playlist that spells it, whichever titles it
        // was built from, so the ids spelling m_path are listed rather than
        // one resolved by titles. Counting them is safe: none creates, one
        // skips, several refuse, and nothing is written on a count alone.
        const size_t existing = djsEnginePlaylistsAtPath(session, m_path).size();
        if (existing == 1) {
            ctx.log().record(label + ": Engine has the playlist \"" + m_path + "\" already; nothing to create");
            return ChangeOutcome::skip();
        }
        if (existing > 1) {
            return ChangeOutcome::failure(
                QStringLiteral("Engine has %1 playlists named %2, so it is not clear which one is meant and no "
                               "other was created. Rename one of them in Engine DJ, then open Sync after "
                               "rekordbox Export again.")
                    .arg(existing)
                    .arg(quotedPath(m_path)));
        }
        if (m_titles.empty()) {
            return ChangeOutcome::failure(titlesUnknown(m_path));
        }
        const std::int64_t id = createEnginePlaylistMarkingFolders(ctx, m_enginePath.toStdString(), root, m_titles,
                                                                    /*spellingMayRepeat=*/false, /*folderLast=*/false,
                                                                    label);
        // The created playlist, by its id, must be the one playlist the path
        // spells now.
        if (djsEnginePlaylistsAtPath(session, m_path) != std::vector<std::int64_t>{id}) {
            return ChangeOutcome::failure(
                QStringLiteral("Engine does not name exactly one playlist %1 after creating it.").arg(quotedPath(m_path)));
        }
        session.noteItemApplied();
        ctx.log().record(label + ": created the Engine playlist \"" + m_path + "\" (id=" + std::to_string(id) + ")");
    } catch (const infrastructure::engine::LeadsToTagLists &e) {
        return leftForTagLists(ctx, e, label);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    return ChangeOutcome::success();
}

RenameEnginePlaylistChange::RenameEnginePlaylistChange(QString enginePath, std::string from, std::string to,
                                                       int itemCountHint, std::vector<std::string> toTitles,
                                                       std::int64_t engineId)
    : m_enginePath(std::move(enginePath))
    , m_from(std::move(from))
    , m_to(std::move(to))
    , m_toTitles(titlesOrOne(m_to, std::move(toTitles)))
    , m_itemCountHint(itemCountHint)
    , m_engineId(engineId)
{
}

QString RenameEnginePlaylistChange::idFor(const std::string &from)
{
    return rekordboxExportSyncOwner() + QStringLiteral(":engine-playlist-rename:") + QString::fromStdString(from);
}

QString RenameEnginePlaylistChange::id() const
{
    return idFor(m_from);
}

QString RenameEnginePlaylistChange::owner() const
{
    return rekordboxExportSyncOwner();
}

QString RenameEnginePlaylistChange::description() const
{
    return QStringLiteral("Rename the playlist %1 to %2 in Engine").arg(quotedPath(m_from), quotedPath(m_to));
}

QString RenameEnginePlaylistChange::subject() const
{
    return QString::fromStdString(m_from);
}

QString RenameEnginePlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString RenameEnginePlaylistChange::verb() const
{
    return QStringLiteral("renamed");
}

QStringList RenameEnginePlaylistChange::formatsTouched() const
{
    return {QStringLiteral("engine")};
}

std::vector<BackupTarget> RenameEnginePlaylistChange::filesToBackup(SaveContext &) const
{
    return engineDatabaseTarget(m_enginePath);
}

ChangeOutcome RenameEnginePlaylistChange::apply(SaveContext &ctx)
{
    if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
        return ChangeOutcome::failure(refusal);
    }
    const std::string label = rekordboxExportSyncOwner().toStdString();
    try {
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, label);
        const std::string root = session.writeRoot();
        // The playlist to rename is found once, by its id, and written by it.
        // Only the spelled path is known for it (the titles are known for
        // the new place only), so every playlist spelling m_from is listed.
        const auto fromIds = djsEnginePlaylistsAtPath(session, m_from);
        if (fromIds.empty()) {
            // "Is anything at the new path?" is a question about the path
            // alone, so a count is right here: exactly one there, and none
            // at m_from, is the rename already done. Nothing is written.
            const auto there = djsEnginePlaylistsAtPath(session, m_to);
            if (there.size() == 1 && (m_engineId == 0 || there.front() == m_engineId)) {
                ctx.log().record(label + ": Engine has \"" + m_to + "\" and no \"" + m_from + "\"; already renamed");
                return ChangeOutcome::skip();
            }
            return ChangeOutcome::failure(
                QStringLiteral("Engine has no playlist %1 any more (probably renamed or removed on the player or in "
                               "Engine DJ since the scan), so it was not renamed. Open Sync after rekordbox Export "
                               "again: it shows what is left to do.")
                    .arg(quotedPath(m_from)));
        }
        if (fromIds.size() > 1) {
            return ChangeOutcome::failure(
                QStringLiteral("Engine has %1 playlists named %2, so it is not clear which one to rename and none was "
                               "renamed. Rename one of them in Engine DJ, then open Sync after rekordbox Export "
                               "again.")
                    .arg(fromIds.size())
                    .arg(quotedPath(m_from)));
        }
        const std::int64_t fromId = fromIds.front();
        if (m_engineId != 0 && fromId != m_engineId) {
            return ChangeOutcome::failure(
                QStringLiteral("Seabass did not rename %1: Engine has another playlist there than when the stick was "
                               "read. Open Sync after rekordbox Export again, then try again.")
                    .arg(quotedPath(m_from)));
        }
        if (m_from == m_to) {
            ctx.log().record(label + ": \"" + m_from + "\" is its own new name; nothing to rename");
            return ChangeOutcome::skip();
        }
        // Read from this save's own write session, so a folder an earlier
        // change of the same save made is there to be found.
        if (m_toTitles.empty()) {
            return ChangeOutcome::failure(titlesUnknown(m_to));
        }
        if (m_toTitles.size() > 1) {
            // Never into the tags' folders (#369); throws.
            (void)djsEnginePlaylistsByTitles(session, {m_toTitles.begin(), m_toTitles.end() - 1});
        }
        const std::string why = infrastructure::engine::engineRenameRefusal(root, m_from, m_toTitles);
        if (!why.empty()) {
            return ChangeOutcome::failure(QStringLiteral("The playlist %1 was not renamed to %2: Engine %3.")
                                              .arg(quotedPath(m_from), quotedPath(m_to), QString::fromStdString(why)));
        }
        std::vector<std::string> notes;
        // The playlist found above is written by its id.
        const bool renamed = infrastructure::engine::renameEnginePlaylistById(root, fromId, m_toTitles, &notes);
        for (const auto &line : notes) {
            ctx.log().record(label + ": " + line);
        }
        if (!renamed) {
            ctx.log().record(label + ": \"" + m_from + "\" is its own new name; nothing to rename");
            return ChangeOutcome::skip();
        }
        // A marked folder renamed here keeps its mark, with the title the
        // save left on the row.
        refreshEngineFolderMarksAfterTreeEdit(ctx, m_enginePath.toStdString(), root, label,
                                              "renaming \"" + m_from + "\" in Engine", {fromId});
        // After the rename the same playlist, by id, is the one at the new
        // path, and nothing is left at the old one.
        if (!infrastructure::engine::enginePlaylistIdsAtPath(root, m_from).empty()
            || djsEnginePlaylistsAtPath(session, m_to) != std::vector<std::int64_t>{fromId}) {
            return ChangeOutcome::failure(QStringLiteral("Engine does not read %1 as renamed to %2 after renaming it.")
                                              .arg(quotedPath(m_from), quotedPath(m_to)));
        }
        session.noteItemApplied();
        ctx.log().record(label + ": renamed the Engine playlist \"" + m_from + "\" to \"" + m_to + "\"");
    } catch (const infrastructure::engine::LeadsToTagLists &e) {
        return leftForTagLists(ctx, e, label);
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(
            QStringLiteral("Engine could not rename the playlist %1 to %2. Open Sync after rekordbox Export "
                           "again, then try again; if it fails the same way, this is the detail to report: %3")
                .arg(quotedPath(m_from), quotedPath(m_to), QString::fromStdString(e.what())));
    }
    return ChangeOutcome::success();
}

namespace
{

// Engine's delete takes everything below the path (#137). The plan stages
// whatever it takes out from below first, so at apply time nothing should
// be left there: whatever is, this save does not delete or move it, and
// the delete is refused (the save goes back whole) rather than take it.
class EmptiedFirstEngineDelete : public OwnedChange
{
public:
    EmptiedFirstEngineDelete(QString enginePath, std::string path, int itemCountHint, std::int64_t engineId)
        : OwnedChange(rekordboxExportSyncOwner(),
                      std::make_unique<DeletePlaylistChange>(QString(), enginePath, path,
                                                             QStringList{QStringLiteral("engine")},
                                                             QStringLiteral("addcue"), itemCountHint,
                                                             rekordboxExportSyncOwner().toStdString()))
        , m_enginePath(std::move(enginePath))
        , m_path(std::move(path))
        , m_itemCountHint(itemCountHint)
        , m_engineId(engineId)
    {
    }

    ChangeOutcome apply(SaveContext &ctx) override
    {
        if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
            return ChangeOutcome::failure(refusal);
        }
        QStringList inside;
        try {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(),
                                                                   m_itemCountHint,
                                                                   rekordboxExportSyncOwner().toStdString());
            // Below by the parent chain of the playlist's id, not by a
            // path prefix, which a "/" inside a title would satisfy for
            // another playlist. Several spelling the path are left to the
            // delete below, which refuses them.
            const auto ids = djsEnginePlaylistsAtPath(session, m_path);
            if (ids.size() == 1 && m_engineId != 0 && ids.front() != m_engineId) {
                return ChangeOutcome::failure(
                    QStringLiteral("Seabass did not delete %1: Engine has another playlist there than when the stick was "
                                   "read. Open Sync after rekordbox Export again, then try again.")
                        .arg(quotedPath(m_path)));
            }
            if (ids.size() == 1) {
                for (const auto &path : infrastructure::engine::enginePlaylistPathsBelowId(session.writeRoot(), ids.front())) {
                    const QString quoted = quotedPath(path);
                    if (!inside.contains(quoted)) {
                        inside << quoted;
                    }
                }
            }
        } catch (const infrastructure::engine::LeadsToTagLists &e) {
            return leftForTagLists(ctx, e, rekordboxExportSyncOwner().toStdString());
        } catch (const std::exception &e) {
            return ChangeOutcome::failure(QString::fromStdString(e.what()));
        }
        if (!inside.isEmpty()) {
            return ChangeOutcome::failure(
                QStringLiteral("Seabass did not delete %1: Engine's copy still holds %2, which this save does not "
                               "delete or move out of it. Delete or move it in Engine DJ, then sync again.")
                    .arg(quotedPath(m_path), inside.join(QStringLiteral(", "))));
        }
        return OwnedChange::apply(ctx);
    }

private:
    QString m_enginePath;
    std::string m_path;
    int m_itemCountHint = 1;
    std::int64_t m_engineId = 0;
};

}  // namespace

std::unique_ptr<PendingChange> deleteEnginePlaylistChange(QString enginePath, std::string path, int itemCountHint,
                                                          std::int64_t engineId)
{
    return std::make_unique<EmptiedFirstEngineDelete>(std::move(enginePath), std::move(path), itemCountHint, engineId);
}

}  // namespace seabass::gui
