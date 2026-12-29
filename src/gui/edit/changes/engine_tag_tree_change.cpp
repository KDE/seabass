// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/engine_tag_tree_change.hpp"

#include <exception>
#include <filesystem>
#include <optional>
#include <utility>

#include "application/path_key.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/local/engine_tag_marks.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

// One spelling of the separator, as the folder marks' file has it.
std::filesystem::path stickRootOf(const QString &enginePath)
{
    return pathFromUtf8(infrastructure::paths::stickRootForCatalogPath(enginePath.toStdString())).make_preferred();
}

}  // namespace

EngineTagTreeChange::EngineTagTreeChange(QString enginePath, Edits edits, int itemCountHint)
    : m_enginePath(std::move(enginePath)), m_edits(std::move(edits)), m_itemCountHint(itemCountHint)
{
}

QString EngineTagTreeChange::idFor()
{
    return rekordboxExportSyncOwner() + QStringLiteral(":engine-my-tags");
}

QString EngineTagTreeChange::owner() const
{
    return rekordboxExportSyncOwner();
}

QString EngineTagTreeChange::description() const
{
    return QStringLiteral("Bring the My Tags to Engine");
}

QString EngineTagTreeChange::subject() const
{
    return QStringLiteral("My Tags");
}

QString EngineTagTreeChange::unit() const
{
    return QStringLiteral("My Tags");
}

QString EngineTagTreeChange::verb() const
{
    return QStringLiteral("updated");
}

QStringList EngineTagTreeChange::formatsTouched() const
{
    return {QStringLiteral("engine")};
}

std::vector<BackupTarget> EngineTagTreeChange::filesToBackup(SaveContext &) const
{
    if (!engineRowWriteRefusal(m_enginePath).isEmpty()) {
        return {};
    }
    const std::string label = rekordboxExportSyncOwner().toStdString();
    const std::filesystem::path stick = stickRootOf(m_enginePath);
    return {{FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()), label},
            {pathToUtf8(infrastructure::paths::stickEngineMyTags(stick)), label, /*removeOnRestoreIfAbsent=*/true},
            {pathToUtf8(infrastructure::paths::stickRekordboxBaselineMore(stick)), label,
             /*removeOnRestoreIfAbsent=*/true}};
}

ChangeOutcome EngineTagTreeChange::apply(SaveContext &ctx)
{
    namespace engine = infrastructure::engine;
    namespace local = infrastructure::local;
    m_changed = 0;
    if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
        return ChangeOutcome::failure(refusal);
    }
    const std::string label = rekordboxExportSyncOwner().toStdString();
    const std::filesystem::path stick = stickRootOf(m_enginePath);
    const auto backUp = [&](const std::string &file) { ctx.backupOnceRemovable(file, label); };
    try {
        domain::EngineTagMarks marks;
        try {
            marks = local::readEngineTagMarks(stick);
        } catch (const local::EngineTagMarksError &e) {
            return ChangeOutcome::failure(
                QStringLiteral("The My Tags were not brought to Engine: Seabass's list of the playlists they are in "
                               "could not be read (%1). Update Seabass if a newer one was used with this stick. "
                               "Otherwise move that file off the stick and sync again: the My Tags folder in Engine "
                               "is then a playlist folder of your own, and a new one is made.")
                    .arg(QString::fromStdString(e.what())));
        }
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, label);
        const std::string root = session.writeRoot();

        domain::EngineTagMarks after;
        std::vector<domain::EngineTagList> lists = engine::engineTagListsNow(marks, root, &after.libraryUuid);
        std::string error;
        local::BaselineMoreWriteNote note;
        if (!local::noteTagsBeingWritten(stick, domain::engineTagNames(lists), backUp, &error, &note)) {
            return ChangeOutcome::failure(
                QStringLiteral("The My Tags were not brought to Engine: Seabass could not note on the stick that it "
                               "changes them (%1). Check that the stick is not full or read-only, then sync again.")
                    .arg(QString::fromStdString(error)));
        }
        if (note.replacedDamaged) {
            ctx.log().record(label + ": the record's companion was damaged, and is begun again (" + note.damage + ")");
        }

        engine::EngineTagTreeWritten written = engine::writeEngineTagTree(root, std::move(lists), m_edits.tree);
        after.lists = std::move(written.lists);
        m_changed = written.changed;
        for (const std::string &line : written.notes) {
            ctx.log().record(label + ": My Tags: " + line);
        }

        if (!written.topInTheWay.empty()) {
            ctx.addSummaryNote(
                QStringLiteral("The My Tags stay in Engine's folder \"%1\", though rekordbox has a playlist of that name "
                               "too: a smart playlist is in the folder, and would lose its place. Move that one out of it "
                               "in Engine DJ, then sync again.")
                    .arg(QString::fromStdString(written.topInTheWay)));
        }

        for (const std::string &title : written.keptWithNewTracks) {
            ctx.addSummaryNote(QStringLiteral("The My Tags playlist \"%1\" was not deleted from Engine: a track was put "
                                              "into it meanwhile. Sync again to decide about it.")
                                   .arg(QString::fromStdString(title)));
        }

        // Engine's row of a file, asked as for a playlist (#488); one that
        // cannot be told is left out and stays to be done.
        const std::string pioneer = ctx.rekordboxPath().toStdString();
        const auto rowOf = [&](const Member &member) -> std::optional<std::int64_t> {
            learnTwoTracks(ctx, pioneer, m_enginePath.toStdString(), member.filePath);
            engine::EngineTrackFileIndex::Spellings spellings;
            const auto ids =
                sharedEngineTrackFiles(ctx, session).idsForFile(member.filePath, spellings, &askWhoseRow(ctx));
            if (ids.size() == 1) {
                return ids.front();
            }
            ctx.log().record(label + ": \"" + member.title + "\" left as it is in the tag \"" + member.tag.category
                             + " > " + member.tag.name + "\": Engine has " + std::to_string(ids.size())
                             + " rows that are surely this file");
            const QString left = (ids.empty() ? QStringLiteral("The My Tags of \"%1\" were not all brought to Engine, "
                                                               "which does not have the track. Sync again to add it.")
                                              : QStringLiteral("The My Tags of \"%1\" were not all brought to Engine, "
                                                               "which has the track more than once. Clean Up can merge "
                                                               "them."))
                                     .arg(QString::fromStdString(member.title));
            if (!ctx.summaryNotes().contains(left)) {
                ctx.addSummaryNote(left);
            }
            return std::nullopt;
        };
        std::map<std::int64_t, std::int64_t> placeOf;
        const auto members = [&](const std::vector<Member> &of) {
            std::vector<engine::EngineTagMember> out;
            for (const Member &member : of) {
                if (const auto row = rowOf(member)) {
                    out.emplace_back(member.tag, *row);
                    if (const auto place = m_edits.placeOf.find(member.filePath); place != m_edits.placeOf.end()) {
                        placeOf.emplace(*row, place->second);
                    }
                }
            }
            return out;
        };
        const auto add = members(m_edits.add);
        const auto remove = members(m_edits.remove);
        // And the places of those that are there already, to go between them.
        if (!add.empty()) {
            std::map<std::string, std::int64_t> placeByKey;
            for (const auto &[file, place] : m_edits.placeOf) {
                placeByKey.emplace(application::normalizedPathKey(file), place);
            }
            const std::filesystem::path library = pathFromUtf8(m_enginePath.toStdString());
            for (const auto &[id, path] : engine::engineTrackPaths(root)) {
                const auto place = placeByKey.find(
                    application::normalizedPathKey(pathToUtf8((library / pathFromUtf8(path)).lexically_normal())));
                if (place != placeByKey.end()) {
                    placeOf.emplace(id, place->second);
                }
            }
        }
        m_changed += static_cast<int>(engine::writeEngineTagMembers(root, after.lists, add, remove, placeOf).size());

        if (after != marks) {
            backUp(pathToUtf8(infrastructure::paths::stickEngineMyTags(stick)));
            if (!local::writeEngineTagMarks(stick, after)) {
                return ChangeOutcome::failure(
                    QStringLiteral("The My Tags were not brought to Engine: Seabass could not write down which playlists "
                                   "they are in (%1), and would take them for playlists of your own. Check that the "
                                   "stick is not full or read-only, then sync again.")
                        .arg(QString::fromStdString(pathToUtf8(infrastructure::paths::stickEngineMyTags(stick)))));
            }
        }
        if (m_changed == 0) {
            ctx.log().record(label + ": the My Tags are in Engine already");
            return ChangeOutcome::skip();
        }
        session.noteItemApplied();
        ctx.log().record(label + ": My Tags: " + std::to_string(m_changed) + " playlists written");
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
