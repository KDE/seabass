// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_origins_save.hpp"

#include <chrono>
#include <memory>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_origins.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "cue-origins";

// The save's store on the stick at `stickRoot`: every record it writes is
// backed up first (noted absent when new) and protected for the change, so
// a change or a save that fails puts it back as it was, and Undo Last Save
// takes it back.
infrastructure::local::StickCueOriginsStore &saveStore(SaveContext &ctx, const std::string &stickRoot)
{
    const std::string key = std::string(Label) + ":" + application::normalizedPathKey(stickRoot);
    return ctx.shared<infrastructure::local::StickCueOriginsStore>(key, [&]() {
        auto made = std::make_unique<infrastructure::local::StickCueOriginsStore>(pathFromUtf8(stickRoot));
        made->setBeforeChange([&ctx](const std::string &file) {
            BackupTarget target;
            target.file = file;
            target.label = Label;
            target.removeOnRestoreIfAbsent = true;
            ctx.backupAllNow({target});
            ctx.protectForThisChange(file);
        });
        return made;
    });
}

}  // namespace

std::string cueOriginsKeyOf(const std::string &catalogPath, const domain::Track &row)
{
    if (catalogPath.empty()) {
        return {};
    }
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    if (!row.filePath.empty()) {
        if (std::string key = analysisLedgerKeyOf(row.filePath, stickRoot); !key.empty()) {
            return key;
        }
    }
    // The analysis file as the catalog names it, from the stick's root.
    std::string anlz = row.analysisFile;
    while (!anlz.empty() && (anlz.front() == '/' || anlz.front() == '\\')) {
        anlz.erase(anlz.begin());
    }
    return anlz.empty() ? std::string() : "anlz:" + application::normalizedPathKey(anlz);
}

std::string cueOriginsFileOf(const std::string &catalogPath, const domain::Track &row)
{
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    if (key.empty()) {
        return {};
    }
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    return pathToUtf8(infrastructure::local::cueOriginsFile(pathFromUtf8(stickRoot), key));
}

void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines)
{
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    if (key.empty()) {
        throw std::runtime_error("the track names neither an audio file nor an analysis file on the stick, so "
                                 "where its cue points were first cannot be recorded");
    }
    const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot);
    auto &store = saveStore(ctx, stickRoot);
    const infrastructure::local::CueOriginsLookup found = store.find(key);
    if (found.status == infrastructure::local::CueOriginsLookup::Status::Damaged) {
        throw std::runtime_error("the record of where its cue points were first cannot be read: " + found.error);
    }
    domain::CueOrigins record = found.status == infrastructure::local::CueOriginsLookup::Status::Found
        ? found.record
        : domain::CueOrigins{key, relative.empty() ? row.analysisFile : "/" + relative, {}};
    const std::int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const domain::CueOrigins updated = domain::withCueMoves(record, library, before, after, movedBy, now, lines);
    if (updated == record) {
        return;
    }
    store.keep(updated);
    ctx.log().record(std::string(Label) + ": recorded " + library + " cue origins of " + record.stickPath + " ("
                     + std::to_string(updated.cues.size()) + " line(s)) before " + movedBy);
}

std::vector<domain::CuePoint> onEngineTimeline(std::vector<domain::CuePoint> cues, double shiftMs)
{
    for (domain::CuePoint &cue : cues) {
        cue.positionMs -= shiftMs;
        if (cue.isLoop) {
            cue.loopEndMs -= shiftMs;
        }
    }
    return cues;
}

}  // namespace seabass::gui
