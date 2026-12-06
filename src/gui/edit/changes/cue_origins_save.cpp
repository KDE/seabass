// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_origins_save.hpp"

#include <QString>

#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_origins.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "cue-origins";

// The save's store on the stick at `stickRoot`: every record it writes or
// moves aside is backed up first (noted absent when new) and protected for
// the change, so a change or a save that fails puts it back as it was, and
// Undo Last Save takes it back.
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

std::string withoutLeadingSlashes(std::string path)
{
    while (!path.empty() && (path.front() == '/' || path.front() == '\\')) {
        path.erase(path.begin());
    }
    return path;
}

QString titleOf(const domain::Track &row)
{
    if (!row.title.empty()) {
        return QString::fromStdString(row.title);
    }
    if (!row.filename.empty()) {
        return QString::fromStdString(row.filename);
    }
    return pathToQString(pathFromUtf8(row.filePath).filename());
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
    const std::string anlz = withoutLeadingSlashes(row.analysisFile);
    return anlz.empty() ? std::string() : "anlz:" + application::normalizedPathKey(anlz);
}

std::string cueOriginsLibraryOf(const std::string &format, const std::string &analysisFile)
{
    if (format == "engine") {
        return format;
    }
    const std::string anlz = withoutLeadingSlashes(analysisFile);
    return anlz.empty() ? format : format + ":" + application::normalizedPathKey(anlz);
}

std::vector<std::string> oneLibraryFilesMovedAlong(const std::vector<std::string> &oneLibraryFiles,
                                                   const std::vector<std::string> &deviceLibraryFiles,
                                                   const std::vector<std::string> &written)
{
    const auto keyOf = [](const std::string &file) {
        return application::normalizedPathKey(withoutLeadingSlashes(file));
    };
    std::set<std::string> device;
    for (const std::string &file : deviceLibraryFiles) {
        device.insert(keyOf(file));
    }
    std::set<std::string> writtenKeys;
    for (const std::string &file : written) {
        writtenKeys.insert(keyOf(file));
    }
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const std::string &file : oneLibraryFiles) {
        const std::string key = keyOf(file);
        if (!file.empty() && device.count(key) == 0 && writtenKeys.count(key) == 1 && seen.insert(key).second) {
            out.push_back(file);
        }
    }
    return out;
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

std::optional<BackupTarget> cueOriginsBackupTarget(const std::string &catalogPath, const domain::Track &row,
                                                   const std::string &label)
{
    const std::string file = cueOriginsFileOf(catalogPath, row);
    if (file.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(pathFromUtf8(file), ec).type();
    if (type != std::filesystem::file_type::regular && type != std::filesystem::file_type::not_found) {
        return std::nullopt;
    }
    BackupTarget target;
    target.file = file;
    target.label = label;
    target.removeOnRestoreIfAbsent = true;
    return target;
}

void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines)
{
    using Status = infrastructure::local::CueOriginsLookup::Status;
    const bool passOver = lines == domain::CueOriginLines::ContinueOnly;
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    if (key.empty()) {
        if (passOver) {
            return;
        }
        throw std::runtime_error("the track names neither an audio file nor an analysis file on the stick, so "
                                 "where its cue points were first cannot be recorded");
    }
    const std::int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    auto &store = saveStore(ctx, stickRoot);
    try {
        const infrastructure::local::CueOriginsLookup found = store.find(key);
        const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot);
        domain::CueOrigins record{key, relative.empty() ? row.analysisFile : "/" + relative, {}};
        if (found.status == Status::Found) {
            record = found.record;
        } else if (found.status == Status::Blocked) {
            throw std::runtime_error(found.error);
        } else if (found.status == Status::Damaged) {
            if (passOver || !CueOriginsDamagedMovedAside) {
                throw std::runtime_error("it cannot be read: " + found.error);
            }
            const domain::CueOrigins updated = domain::withCueMoves(record, library, before, after, movedBy, now, lines);
            if (updated.cues.empty()) {
                return;  // nothing moves: the damaged record is left as it is
            }
            const std::string aside = store.moveAside(key, now);
            ctx.addSummaryNote(QStringLiteral("The record of where the cue points of \"%1\" were first could not be "
                                              "read. It was set aside and a new one started.")
                                   .arg(titleOf(row)));
            ctx.log().record(std::string(Label) + ": " + found.error + "; moved aside to " + aside
                             + ", a new record started");
        }
        const domain::CueOrigins updated = domain::withCueMoves(record, library, before, after, movedBy, now, lines);
        if (updated == record) {
            return;
        }
        store.keep(updated);
        ctx.log().record(std::string(Label) + ": recorded " + library + " cue origins of " + record.stickPath + " ("
                         + std::to_string(updated.cues.size()) + " line(s)) before " + movedBy);
    } catch (const std::exception &e) {
        if (!passOver) {
            throw;
        }
        ctx.log().record(std::string(Label) + ": went on without the cue origins of " + key + " (" + movedBy
                         + "): " + e.what());
    }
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
