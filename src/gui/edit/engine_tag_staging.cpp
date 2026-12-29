// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/engine_tag_staging.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <utility>

#include "application/path_key.hpp"
#include "domain/engine_tag_tree.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

class RecordingEngineTags final : public OwnedChange
{
public:
    RecordingEngineTags(std::unique_ptr<PendingChange> record, std::shared_ptr<const domain::TagPlanInput> planned,
                        std::set<std::string> leftAsIs, QString enginePath)
        : OwnedChange(rekordboxExportSyncOwner(), std::move(record)), m_planned(std::move(planned)),
          m_leftAsIs(std::move(leftAsIs)), m_enginePath(std::move(enginePath))
    {
    }

    // The record's own id and keys, as staged without the tags.
    QString id() const override { return inner().id(); }
    QStringList unitKeys() const override { return inner().unitKeys(); }

    void beforeSave(SaveContext &ctx) override
    {
        OwnedChange::beforeSave(ctx);
        ctx.readTagsAfterCommit([planned = m_planned, leftAsIs = m_leftAsIs, engine = m_enginePath.toStdString()] {
            return engineTagsAfterCommit(*planned, leftAsIs, engine);
        });
    }

private:
    std::shared_ptr<const domain::TagPlanInput> m_planned;
    std::set<std::string> m_leftAsIs;
    QString m_enginePath;
};

}  // namespace

std::optional<EngineTagTreeChange::Edits> engineTagEdits(const domain::TagPlanInput &input,
                                                         const std::vector<const domain::TagEdit *> &ticked,
                                                         const std::set<std::string> &adding, bool newTopTitles)
{
    std::optional<domain::TagTreeWork> work = domain::tagTreeWork(input, ticked, adding, newTopTitles);
    if (!work) {
        return std::nullopt;
    }
    EngineTagTreeChange::Edits edits;
    edits.tree = std::move(work->tree);
    for (const auto &[tag, member] : work->add) {
        edits.add.push_back({tag, member.filePath, member.title});
    }
    for (const auto &[tag, member] : work->remove) {
        edits.remove.push_back({tag, member.filePath, member.title});
    }
    for (const domain::TagPlanInput::File &file : input.files) {
        if (!file.tags.tags.empty()) {
            edits.placeOf.emplace(file.engineFile.empty() ? file.filePath : file.engineFile, file.place);
        }
    }
    return edits;
}

infrastructure::local::TagsAfterCommit engineTagsAfterCommit(const domain::TagPlanInput &planned,
                                                             const std::set<std::string> &leftAsIs,
                                                             const std::string &enginePath)
{
    namespace engine = infrastructure::engine;
    domain::TagPlanInput after = planned;
    const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(
        enginePath, infrastructure::StickDatabaseRead::IfNoCopy::Make, infrastructure::ReadFor::Writing);
    std::string error;
    after.lists = engine::engineTagLists(enginePath, read.rootUtf8(), &error).lists;
    if (!error.empty()) {
        throw std::runtime_error(error);
    }
    after.members = engine::engineTagMembers(after.lists, read.rootUtf8());
    after.plannedAs.emplace();
    for (const domain::EngineTagList &list : planned.lists) {
        if (list.role == domain::EngineTagList::Role::Tag) {
            after.plannedAs->emplace(list.id, list.tag);
        }
    }

    // Engine's row of each track, one the save brought too. By the exact file
    // where the stick tells two of one key apart (#474).
    std::set<std::int64_t> there;
    std::map<std::string, std::vector<std::int64_t>> byFile;
    std::map<std::string, std::vector<std::int64_t>> byKey;
    const std::filesystem::path library = pathFromUtf8(enginePath);
    for (const auto &[id, path] : engine::engineTrackPaths(read.rootUtf8())) {
        const std::string file = pathToUtf8((library / pathFromUtf8(path)).lexically_normal());
        there.insert(id);
        byFile[file].push_back(id);
        byKey[application::normalizedPathKey(file)].push_back(id);
    }
    for (domain::TagPlanInput::File &file : after.files) {
        if (file.engineId != 0 && there.contains(file.engineId)) {
            continue;
        }
        file.engineId = 0;
        file.rowIsNew = true;
        const std::string name = pathToUtf8(pathFromUtf8(file.filePath).lexically_normal());
        const auto &rows = file.apart ? byFile : byKey;
        const auto found = rows.find(file.apart ? name : application::normalizedPathKey(name));
        if (found != rows.end() && found->second.size() == 1) {
            file.engineId = found->second.front();
        }
    }

    domain::TagsToRecord record = domain::tagsToRecordAfter(after, leftAsIs);
    infrastructure::local::TagsAfterCommit out;
    out.agreed = std::move(record.agreed);
    out.apartPaths = std::move(record.apart);
    out.afterInterrupted = planned.recorded.interrupted;
    out.stillOpen = record.open;
    out.vocabulary = std::move(record.vocabulary);
    return out;
}

std::unique_ptr<PendingChange> recordingEngineTags(std::unique_ptr<PendingChange> record,
                                                   std::shared_ptr<const domain::TagPlanInput> planned,
                                                   std::set<std::string> leftAsIs, QString enginePath)
{
    return std::make_unique<RecordingEngineTags>(std::move(record), std::move(planned), std::move(leftAsIs),
                                                 std::move(enginePath));
}

}  // namespace seabass::gui
