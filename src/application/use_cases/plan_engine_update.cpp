// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/plan_engine_update.hpp"
#include "domain/product_names.hpp"

#include <filesystem>
#include <system_error>
#include <utility>

#include "application/path_key.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

std::string stickRelativePathOf(const std::string &filePath, const std::string &stickRoot)
{
    if (filePath.empty() || stickRoot.empty()) {
        return {};
    }
    const std::filesystem::path relative =
        pathFromUtf8(filePath).lexically_normal().lexically_relative(pathFromUtf8(stickRoot).lexically_normal());
    const std::string text = pathToGenericUtf8(relative);
    // lexically_relative climbs out with ".." for a path elsewhere, and
    // answers "" for one on another root name (another drive letter).
    if (text.empty() || text == "." || text.rfind("..", 0) == 0) {
        return {};
    }
    return text;
}

std::function<bool(const std::string &)> fileExistsUnder(const std::string &stickRoot)
{
    return [root = pathFromUtf8(stickRoot)](const std::string &stickRelativePath) {
        if (stickRelativePath.empty()) {
            return false;
        }
        std::error_code ec;
        return std::filesystem::is_regular_file(root / pathFromUtf8(stickRelativePath), ec);
    };
}

void foldEngineUpdateTracksChildren(std::vector<domain::Track> &rekordbox, EngineUpdateStickFacts &facts)
{
    if (facts.tracksChildrenFolded) {
        return;
    }
    facts.tracksChildrenGone =
        domain::foldTracksChildren(rekordbox, facts.rekordboxPlaylists, facts.baseline ? &*facts.baseline : nullptr,
                                   facts.tracksChildren);
    facts.tracksChildrenFolded = true;
}

domain::EngineUpdateInput buildEngineUpdateInput(std::vector<domain::Track> rekordbox,
                                                 std::vector<domain::Track> engine, EngineUpdateStickFacts facts)
{
    foldEngineUpdateTracksChildren(rekordbox, facts);
    domain::EngineUpdateInput in;
    in.tracksChildrenGone = std::move(facts.tracksChildrenGone);
    in.rekordbox = std::move(rekordbox);
    in.engine = std::move(engine);
    in.rekordboxPlaylists = std::move(facts.rekordboxPlaylists);
    in.enginePlaylists = std::move(facts.enginePlaylists);
    in.baseline = std::move(facts.baseline);
    in.currentSequence = facts.currentSequence;
    in.enginePdbImportKey = std::move(facts.enginePdbImportKey);
    in.stickRelativeOf = [root = std::move(facts.stickRoot)](const std::string &filePath) {
        return stickRelativePathOf(filePath, root);
    };
    in.pathKeyOf = [](const std::string &stickRelativePath) { return normalizedPathKey(stickRelativePath); };
    in.fileExists = std::move(facts.fileExists);
    in.stickFiles = &SyncLibraries::stickFiles();
    return in;
}

std::vector<std::pair<const domain::Track *, const domain::Track *>>
engineUpdatePairs(const std::vector<domain::Track> &rekordbox, const std::vector<domain::Track> &engine)
{
    std::vector<domain::Track> rows;
    std::vector<const domain::Track *> original;
    for (const auto &track : engine) {
        if (track.streamingSource.empty()) {
            rows.push_back(track);
            original.push_back(&track);
        }
    }
    std::vector<std::pair<const domain::Track *, const domain::Track *>> pairs;
    for (const auto &[r, e] :
         domain::matchTracks(rekordbox, rows, domain::MatchScope::OneStick, &SyncLibraries::stickFiles())) {
        pairs.emplace_back(r, original[static_cast<std::size_t>(e - rows.data())]);
    }
    return pairs;
}


std::string engineUpdateIntroText(const domain::EngineUpdateProposal &proposal)
{
    if (proposal.hasBaseline) {
        return "Compared with how this stick looked when Seabass last saved it, export "
               + std::to_string(proposal.baselineSequence) + ".";
    }
    return "No earlier record of this stick. What rekordbox has and " + std::string(domain::product_names::kEngineDj)
           + " lacks is taken as added in rekordbox "
           "and is selected; what " + std::string(domain::product_names::kEngineDj) + " has and rekordbox lacks is left for you to decide. Anything you leave "
           "undecided counts as " + std::string(domain::product_names::kEngineDj) + "'s own from now on and is not asked again.";
}

}  // namespace seabass::application
