// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QString>

#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "gui/edit/changes/engine_tag_tree_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"

// How Sync after Rekordbox Export stages the My Tags (#369): the ticked rows
// of domain/engine_tag_planning.hpp as the one change that writes them, and
// the record of what both sides have afterwards.
namespace seabass::gui
{

// domain::tagTreeWork() as EngineTagTreeChange takes it; the arguments are
// the same.
std::optional<EngineTagTreeChange::Edits> engineTagEdits(const domain::TagPlanInput &input,
                                                         const std::vector<const domain::TagEdit *> &ticked,
                                                         const std::set<std::string> &adding, bool newTopTitles);

// domain::tagsToRecordAfter() with Engine read anew from the stick. Throws
// when it does not read.
infrastructure::local::TagsAfterCommit engineTagsAfterCommit(const domain::TagPlanInput &planned,
                                                             const std::set<std::string> &leftAsIs,
                                                             const std::string &enginePath);

// `record`, which writes the save's record, having the save read the tags back
// first (SaveContext::readTagsAfterCommit()).
std::unique_ptr<PendingChange> recordingEngineTags(std::unique_ptr<PendingChange> record,
                                                   std::shared_ptr<const domain::TagPlanInput> planned,
                                                   std::set<std::string> leftAsIs,
                                                   QString enginePath);

}  // namespace seabass::gui
