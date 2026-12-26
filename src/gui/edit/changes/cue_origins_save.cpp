// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/cue_origins_save.hpp"

#include <QString>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <optional>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_origins.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;
using infrastructure::local::CueOriginsLookup;
using infrastructure::local::StickCueOriginsStore;
constexpr const char *Label = "cue-origins";

// One save's records on one stick (see recordCueMoves()): what the changes
// that landed moved, written at the end of the save, each file once.
struct SaveCueOrigins
{
    explicit SaveCueOrigins(const std::string &root) : stickRoot(root), store(pathFromUtf8(root)) {}

    struct Staged
    {
        domain::CueOrigins record;
        std::string file;
        // The record on the stick is damaged: set aside when written.
        bool aside = false;
        std::string asideOf;  // the track's key; the file, damaged whole
        std::string asideError;
        // The libraries this change recorded (one line set each).
        std::set<std::string> libraries;
        // A cue of it goes into a scratch copy first.
        bool inScratch = false;
        std::vector<std::string> logs;
        QString title;
        // The record a Seabass before 2fc51b528 kept of the name under its
        // old key, in that key's file (#487): taken away when the save
        // ends, its lines under today's key.
        std::string earlierKey;
        std::string earlierFile;
    };

    std::string stickRoot;
    StickCueOriginsStore store;
    // Each file as the save found it, read once.
    std::map<std::string, StickCueOriginsStore::File> files;
    // Where each damaged record goes, by key (Staged::asideOf).
    std::map<std::string, std::string> asideNames;
    std::map<std::string, Staged> landed;
    std::map<std::string, Staged> thisChange;
    bool changeHooked = false;
    bool finishHooked = false;

    const StickCueOriginsStore::File &fileAt(const std::string &file)
    {
        auto it = files.find(file);
        if (it == files.end()) {
            it = files.emplace(file, store.load(pathFromUtf8(file))).first;
        }
        return it->second;
    }

    // The name's record a Seabass before 2fc51b528 kept under its old key,
    // in that key's file (#487), noted in `staged`; the record itself where
    // `key` has none (`foundHere` false).
    void fromEarlier(Staged &staged, const std::string &key, bool foundHere)
    {
        const std::string earlier = infrastructure::local::earlierCueOriginsKey(key);
        if (earlier.empty()) {
            return;
        }
        const std::string file = pathToUtf8(infrastructure::local::cueOriginsFile(pathFromUtf8(stickRoot), earlier));
        const StickCueOriginsStore::File &there = fileAt(file);
        if (there.status != CueOriginsLookup::Status::Found) {
            return;
        }
        CueOriginsLookup found = infrastructure::local::lookupCueOrigins(there.content, earlier);
        if (found.status != CueOriginsLookup::Status::Found) {
            return;
        }
        staged.earlierKey = earlier;
        staged.earlierFile = file;
        if (!foundHere) {
            found.record.pathKey = key;
            staged.record = std::move(found.record);
        }
    }

    // Every record this save wrote or is to write: its file, and the
    // record as the save found it.
    struct Touched
    {
        std::string file;
        std::optional<domain::CueOrigins> found;
    };
    std::map<std::string, Touched> touched;
    void touch(const std::string &key, const std::string &file)
    {
        if (touched.count(key) != 0) {
            return;
        }
        const StickCueOriginsStore::File &was = fileAt(file);
        const CueOriginsLookup found = was.status == CueOriginsLookup::Status::Found
            ? infrastructure::local::lookupCueOrigins(was.content, key)
            : CueOriginsLookup{};
        touched[key] = {file, found.status == CueOriginsLookup::Status::Found
                                  ? std::optional<domain::CueOrigins>(found.record)
                                  : std::nullopt};
    }
    // Landed, with cues in a scratch copy: on the stick before it is.
    std::set<std::string> beforeCommit;

    // `record`, with the lines it takes the place of, on the stick now:
    // the stick's cues are then at a place one of its lines has, whether
    // the cue write after this lands or not.
    domain::CueOrigins ahead(const std::string &key, const domain::CueOrigins &record) const
    {
        domain::CueOrigins out = record;
        if (const auto it = landed.find(key); it != landed.end()) {
            out = domain::cueOriginsAhead(it->second.record, out);
        }
        if (const auto it = touched.find(key); it != touched.end() && it->second.found) {
            out = domain::cueOriginsAhead(*it->second.found, out);
        }
        return out;
    }

    void writeBeforeCommit()
    {
        std::map<std::string, StickCueOriginsStore::Update> updates;
        for (const std::string &key : beforeCommit) {
            const Staged &staged = landed.at(key);
            StickCueOriginsStore::Update &update = updates[staged.file];
            // No line left: they went to another name (carryCueOrigins()).
            if (domain::CueOrigins record = ahead(key, staged.record); !record.cues.empty()) {
                update.records.push_back(std::move(record));
            }
            if (staged.aside) {
                update.asideKeys.insert(key);
                update.asideName = asideNames.at(staged.asideOf);
            }
        }
        for (const auto &[file, update] : updates) {
            try {
                store.write(pathFromUtf8(file), update);
            } catch (const std::exception &e) {
                throw std::runtime_error(std::string("Could not write where the cue points were first: ") + e.what());
            }
        }
        beforeCommit.clear();
    }

    // The save is over: each record as it ended, without the lines kept
    // for a save that stops, nor those of a change that was left alone.
    // Nothing is lost when this fails, so the save does not.
    void finish(SaveContext &ctx)
    {
        std::map<std::string, StickCueOriginsStore::Update> updates;
        for (const auto &[key, was] : touched) {
            StickCueOriginsStore::Update &update = updates[was.file];
            if (const auto it = landed.find(key); it != landed.end()) {
                if (it->second.record.cues.empty()) {
                    update.takeAway.insert(key);
                } else {
                    update.records.push_back(it->second.record);
                }
            } else if (was.found) {
                update.records.push_back(*was.found);
            } else {
                update.takeAway.insert(key);
            }
        }
        for (const auto &[file, update] : updates) {
            try {
                store.write(pathFromUtf8(file), update);
            } catch (const std::exception &e) {
                ctx.log().record(std::string(Label) + ": could not tidy " + file + ": " + e.what());
            }
        }
        for (const auto &[key, staged] : landed) {
            for (const std::string &line : staged.logs) {
                ctx.log().record(line);
            }
            if (staged.aside) {
                ctx.log().record(std::string(Label) + ": " + staged.asideError + "; set aside in "
                                 + asideNames.at(staged.asideOf) + ", a new record started");
                ctx.addSummaryNote(QStringLiteral("The record of where the cue points of \"%1\" were first could "
                                                  "not be read. It was set aside and a new one started.")
                                       .arg(staged.title));
            }
        }
        landed.clear();
        touched.clear();
    }
};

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

// Backed up (noted absent when new) and protected the first time a change
// stages into it: Undo Last Save puts it back, and a save that fails after
// it was written puts it back too.
void protectFile(SaveContext &ctx, const std::string &file)
{
    BackupTarget target;
    target.file = file;
    target.label = Label;
    target.removeOnRestoreIfAbsent = true;
    ctx.backupAllNow({target});
    ctx.protectForThisChange(file);
}

// The record `staged` was found under before 2fc51b528 (#487), backed up and
// taken away when the save ends: its lines are under today's key now.
void leaveEarlier(SaveContext &ctx, SaveCueOrigins &save, const SaveCueOrigins::Staged &staged)
{
    if (staged.earlierKey.empty()) {
        return;
    }
    save.touch(staged.earlierKey, staged.earlierFile);
    protectFile(ctx, staged.earlierFile);
    SaveCueOrigins::Staged gone;
    gone.file = staged.earlierFile;
    gone.record = domain::CueOrigins{staged.earlierKey, staged.record.stickPath, {}};
    save.thisChange[staged.earlierKey] = std::move(gone);
}

// The save's records of one stick, with its hooks set for the change
// running now.
SaveCueOrigins &saveOriginsOf(SaveContext &ctx, const std::string &stickRoot)
{
    auto &save = ctx.sharedForWholeSave<SaveCueOrigins>(
        std::string(Label) + ":" + application::normalizedPathKey(stickRoot),
        [&]() { return std::make_unique<SaveCueOrigins>(stickRoot); });
    if (!save.finishHooked) {
        save.finishHooked = true;
        // Written once the changes are done, unless the save goes
        // back. A cancel keeps the changes that landed, and theirs.
        ctx.onFinishFirst([&ctx, s = &save](bool) {
            if (!ctx.saveFailed()) {
                s->writeBeforeCommit();
            }
        });
        ctx.onFinishLast([&ctx, s = &save](bool) {
            if (!ctx.saveFailed()) {
                s->finish(ctx);
            }
        });
    }
    if (!save.changeHooked) {
        save.changeHooked = true;
        ctx.onThisChangeEnd([s = &save](bool done) {
            s->changeHooked = false;
            if (done) {
                for (auto &[k, staged] : s->thisChange) {
                    if (staged.inScratch) {
                        s->beforeCommit.insert(k);
                    }
                    s->landed[k] = std::move(staged);
                }
            }
            s->thisChange.clear();
        });
    }
    return save;
}

}  // namespace

std::string stickRelativeAnalysisFile(const std::string &stickRoot, const std::string &file)
{
    const std::string relative = application::stickRelativePathOf(file, stickRoot);
    return relative.empty() ? file : "/" + relative;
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

std::optional<BackupTarget> cueOriginsBackupTarget(const std::string &catalogPath, const domain::Track &row,
                                                   const std::string &label)
{
    return cueOriginsBackupTargetAt(cueOriginsFileOf(catalogPath, row), label);
}

std::optional<BackupTarget> cueOriginsBackupTargetAt(const std::string &file, const std::string &label)
{
    if (file.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const auto type = fs::symlink_status(pathFromUtf8(file), ec).type();
    if (type != fs::file_type::regular && type != fs::file_type::not_found) {
        return std::nullopt;
    }
    BackupTarget target;
    target.file = file;
    target.label = label;
    target.removeOnRestoreIfAbsent = true;
    return target;
}

bool carryCueOrigins(SaveContext &ctx, const std::string &stickRoot, const std::string &oldKey,
                     const std::string &newKey, const std::string &newStickPath, bool rekordbox, bool engine)
{
    using Status = CueOriginsLookup::Status;
    SaveCueOrigins &save = saveOriginsOf(ctx, stickRoot);
    // A record as this change sees it, as recordCueMoves() does.
    const auto stagedOf = [&](const std::string &key) {
        SaveCueOrigins::Staged staged;
        if (const auto it = save.thisChange.find(key); it != save.thisChange.end()) {
            return it->second;
        }
        if (const auto it = save.landed.find(key); it != save.landed.end()) {
            staged = it->second;
            staged.libraries.clear();
            staged.inScratch = false;
            return staged;
        }
        staged.file = pathToUtf8(infrastructure::local::cueOriginsFile(pathFromUtf8(stickRoot), key));
        staged.record = domain::CueOrigins{key, newStickPath, {}};
        const StickCueOriginsStore::File &file = save.fileAt(staged.file);
        const CueOriginsLookup found = file.status == Status::Found
            ? infrastructure::local::lookupCueOrigins(file.content, key)
            : CueOriginsLookup{file.status, {}, file.error};
        if (found.status == Status::Found) {
            staged.record = found.record;
        } else if (found.status != Status::None) {
            throw std::runtime_error(staged.file + ": " + found.error);
        }
        save.fromEarlier(staged, key, found.status == Status::Found);
        return staged;
    };
    SaveCueOrigins::Staged from = stagedOf(oldKey);
    const auto goes = [&](const domain::CueOrigin &line) { return line.library == "engine" ? engine : rekordbox; };
    if (std::none_of(from.record.cues.begin(), from.record.cues.end(), goes)) {
        return false;
    }
    SaveCueOrigins::Staged to = stagedOf(newKey);
    to.record.stickPath = newStickPath;
    for (const domain::CueOrigin &line : from.record.cues) {
        if (goes(line)) {
            std::erase(to.record.cues, line);
            to.record.cues.push_back(line);
        }
    }
    std::erase_if(from.record.cues, goes);
    save.touch(oldKey, from.file);
    save.touch(newKey, to.file);
    protectFile(ctx, from.file);
    protectFile(ctx, to.file);
    leaveEarlier(ctx, save, from);
    leaveEarlier(ctx, save, to);
    StickCueOriginsStore::Update update;
    update.records.push_back(save.ahead(newKey, to.record));
    if (to.aside) {
        update.asideKeys.insert(newKey);
        update.asideName = save.asideNames.at(to.asideOf);
    }
    save.store.write(pathFromUtf8(to.file), update);
    save.thisChange[oldKey] = std::move(from);
    save.thisChange[newKey] = std::move(to);
    return true;
}

namespace
{

// The row's record with its lines changed by `edit`, which says how many it
// changed; `did` is the log's word for it. None: the record is not touched,
// nor one that is not there or cannot be read. Written with the save's other
// records when it ends.
void editCueOrigins(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row, int pad,
                    const std::string &did, const std::function<std::size_t(std::vector<domain::CueOrigin> &)> &edit)
{
    using Status = CueOriginsLookup::Status;
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    if (key.empty()) {
        return;
    }
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    SaveCueOrigins &save = saveOriginsOf(ctx, stickRoot);
    SaveCueOrigins::Staged staged;
    if (const auto it = save.thisChange.find(key); it != save.thisChange.end()) {
        staged = it->second;
    } else if (const auto landed = save.landed.find(key); landed != save.landed.end()) {
        staged = landed->second;
        staged.libraries.clear();
        staged.inScratch = false;
    } else {
        staged.file = pathToUtf8(infrastructure::local::cueOriginsFile(pathFromUtf8(stickRoot), key));
        const StickCueOriginsStore::File &file = save.fileAt(staged.file);
        const CueOriginsLookup found = file.status == Status::Found
            ? infrastructure::local::lookupCueOrigins(file.content, key)
            : CueOriginsLookup{file.status, {}, file.error};
        if (found.status == Status::Found) {
            staged.record = found.record;
        } else if (found.status != Status::None) {
            ctx.log().record(std::string(Label) + ": no lines of " + key + " " + did + ": " + found.error);
            return;
        }
        save.fromEarlier(staged, key, found.status == Status::Found);
        if (found.status != Status::Found && staged.earlierKey.empty()) {
            return;
        }
    }
    const std::size_t changed = edit(staged.record.cues);
    if (changed == 0) {
        return;
    }
    save.touch(key, staged.file);
    protectFile(ctx, staged.file);
    leaveEarlier(ctx, save, staged);
    staged.title = titleOf(row);
    staged.logs.push_back(std::string(Label) + ": " + did + " " + std::to_string(changed) + " line(s) of hot cue "
                          + std::to_string(pad) + " of " + staged.record.stickPath + ", set by hand");
    save.thisChange[key] = std::move(staged);
}

// An Engine loop on the pad is not the pad's cue.
bool isOfPad(const domain::CueOrigin &line, int pad)
{
    return line.origin.kind == domain::CuePoint::Kind::Hot && line.origin.hotCueNumber == pad
        && !(line.library == "engine" && line.origin.isLoop);
}

}  // namespace

void endCueOrigins(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row, int pad)
{
    editCueOrigins(ctx, catalogPath, row, pad, "ended", [&](std::vector<domain::CueOrigin> &lines) {
        return std::erase_if(lines, [&](const domain::CueOrigin &line) { return isOfPad(line, pad); });
    });
}

void labelCueOrigins(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row, int pad,
                     const domain::CueLabel &label)
{
    const std::string library = cueOriginsLibraryOf(row.format, row.analysisFile);
    editCueOrigins(ctx, catalogPath, row, pad, "named", [&](std::vector<domain::CueOrigin> &lines) {
        std::size_t changed = 0;
        for (domain::CueOrigin &line : lines) {
            if (line.library != library || !isOfPad(line, pad)) {
                continue;
            }
            const domain::CueOrigin was = line;
            line.origin.comment = label.name.value_or(line.origin.comment);
            line.origin.color = label.color.value_or(line.origin.color);
            changed += line == was ? 0 : 1;
        }
        return changed;
    });
}

void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines, const domain::BackedUpCueOrigins *backedUp)
{
    using Status = CueOriginsLookup::Status;
    bool passOver = lines == domain::CueOriginLines::ContinueOnly;
    const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(catalogPath);
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    try {
        const std::int64_t now =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (key.empty()) {
            // No key, so no record can be there: refused only when a cue
            // moves (nothing to record otherwise).
            if (domain::withCueMoves(domain::CueOrigins{}, library, before, after, movedBy, now, lines).cues.empty()) {
                return;
            }
            throw std::runtime_error("the track names neither an audio file nor an analysis file on the stick, so "
                                     "where its cue points were first cannot be recorded");
        }
        auto &save = saveOriginsOf(ctx, stickRoot);

        // The record as this change sees it: as staged by it, as an
        // earlier change of the save left it, or as the stick holds it.
        SaveCueOrigins::Staged staged;
        if (const auto it = save.thisChange.find(key); it != save.thisChange.end()) {
            staged = it->second;
            if (staged.libraries.count(library) != 0) {
                // A second row of one library and analysis file (two Engine
                // rows of the file): its cues are the same list.
                ctx.log().record(std::string(Label) + ": " + library + " lines of " + key
                                 + " recorded already by this change");
                return;
            }
        } else if (const auto landed = save.landed.find(key); landed != save.landed.end()) {
            staged = landed->second;
            staged.libraries.clear();
            staged.inScratch = false;
        } else {
            staged.file = pathToUtf8(infrastructure::local::cueOriginsFile(pathFromUtf8(stickRoot), key));
            const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot);
            staged.record = domain::CueOrigins{key, relative.empty() ? row.analysisFile : "/" + relative, {}};
            const StickCueOriginsStore::File &file = save.fileAt(staged.file);
            if (file.status == Status::Blocked || file.status == Status::Unreadable) {
                throw std::runtime_error(file.error);
            }
            const CueOriginsLookup found = file.status == Status::Found
                ? infrastructure::local::lookupCueOrigins(file.content, key)
                : CueOriginsLookup{};
            if (found.status == Status::Found || found.status == Status::None) {
                save.fromEarlier(staged, key, found.status == Status::Found);
            }
            if (file.status == Status::Found) {
                if (found.status == Status::Found) {
                    staged.record = found.record;
                } else if (found.status == Status::Damaged) {
                    // Passed over, unless a backup may have its lines. A
                    // newer Seabass's is not damaged.
                    if ((passOver && (!backedUp || file.content.newerFormat)) || !CueOriginsDamagedMovedAside) {
                        throw std::runtime_error(staged.file + " cannot be read: " + found.error);
                    }
                    staged.aside = true;
                    staged.asideOf = found.wholeFile ? staged.file : key;
                    staged.asideError = staged.file + ": " + found.error;
                }
            }
        }
        domain::CueOrigins updated = domain::withCueMoves(staged.record, library, before, after, movedBy, now, lines);
        if (backedUp) {
            passOver = passOver || updated == staged.record;
            updated = domain::withBackedUpLines(staged.record, *backedUp, library, before, after, movedBy, now, lines);
        }
        if (updated == staged.record) {
            return;  // nothing moves (a damaged record is then left as it is)
        }
        save.touch(key, staged.file);
        protectFile(ctx, staged.file);
        leaveEarlier(ctx, save, staged);
        if (staged.aside) {
            auto name = save.asideNames.find(staged.asideOf);
            if (name == save.asideNames.end()) {
                std::set<std::string> given;
                for (const auto &[of, taken] : save.asideNames) {
                    given.insert(taken);
                }
                name = save.asideNames
                           .emplace(staged.asideOf, save.store.asideNameFor(pathFromUtf8(staged.file), now, given))
                           .first;
            }
            protectFile(ctx, name->second);
        }
        // A scratch copy of m.db reaches the stick when the save ends:
        // written then, each file once. Everything else is about to be
        // written to the stick itself, so the record goes first (#241).
        if (library == "engine" && ctx.writesScratchCopyOf(FormatWriteSession::databaseFileFor("engine", catalogPath))) {
            staged.inScratch = true;
        } else {
            StickCueOriginsStore::Update update;
            domain::CueOrigins first = updated;
            if (const auto it = save.thisChange.find(key); it != save.thisChange.end()) {
                first = domain::cueOriginsAhead(it->second.record, first);
            }
            update.records.push_back(save.ahead(key, first));
            if (staged.aside) {
                update.asideKeys.insert(key);
                update.asideName = save.asideNames.at(staged.asideOf);
            }
            save.store.write(pathFromUtf8(staged.file), update);
            if (staged.aside) {
                ctx.log().record(std::string(Label) + ": damaged records of " + staged.file + " are in "
                                 + update.asideName);
            }
        }
        staged.record = updated;
        staged.libraries.insert(library);
        staged.title = titleOf(row);
        staged.logs.push_back(std::string(Label) + ": recorded " + library + " cue origins of "
                              + staged.record.stickPath + " (" + std::to_string(updated.cues.size())
                              + " line(s)) before " + movedBy);
        save.thisChange[key] = std::move(staged);
    } catch (const std::exception &e) {
        if (!passOver) {
            throw;
        }
        ctx.log().record(std::string(Label) + ": went on without the cue origins of " + key + " (" + movedBy
                         + "): " + e.what());
    }
}

namespace
{

// A catalog's rows, read once a save, whose cues are read again from the
// analysis files when asked, so a record sees what earlier changes of the
// save wrote (as Sync's check reads them).
template <class Reader>
struct RowsForRecord
{
    explicit RowsForRecord(const std::string &catalogPath) : reader(catalogPath), rows(reader.readTracks()) {}
    const domain::Track &rowOf(const std::string &sourceId) const
    {
        for (const domain::Track &row : rows) {
            if (row.sourceId == sourceId) {
                return row;
            }
        }
        throw std::runtime_error("no row id=" + sourceId + " in the catalog");
    }
    std::vector<domain::CuePoint> cuesOf(const std::string &sourceId)
    {
        std::vector<domain::Track> one{rowOf(sourceId)};
        reader.fillCues(one);
        return one.front().cues;
    }
    Reader reader;
    std::vector<domain::Track> rows;
};

}  // namespace

namespace
{

template <class Reader>
RowsForRecord<Reader> &rowsForRecord(SaveContext &ctx, const std::string &format, const std::string &catalogPath)
{
    using Rows = RowsForRecord<Reader>;
    return ctx.shared<Rows>("cue-origins:rows:" + format + ":" + catalogPath,
                            [&]() { return std::make_unique<Rows>(catalogPath); });
}

}  // namespace

std::vector<domain::CuePoint> cuesForRecord(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                                            infrastructure::engine::LibdjinteropEngineCueWriter *engine)
{
    if (row.format == "engine") {
        std::optional<std::vector<domain::CuePoint>> stored;
        if (engine) {
            stored = engine->storedCues(row.sourceId);
        } else {
            // Opened for this one read and closed again, as Sync's check
            // does: a connection held across the save would keep m.db open.
            infrastructure::engine::LibdjinteropEngineCueWriter reader(catalogPath);
            useSaveLeadIns(ctx, reader, catalogPath);
            stored = reader.storedCues(row.sourceId);
        }
        if (!stored) {
            throw std::runtime_error("no Engine row id=" + row.sourceId);
        }
        return *stored;
    }
    if (row.format == "rekordbox") {
        return rowsForRecord<infrastructure::rekordbox::KaitaiRekordboxReader>(ctx, row.format, catalogPath)
            .cuesOf(row.sourceId);
    }
    if (row.format == "onelibrary") {
        // The analysis file the row names, read as OneLibraryReader reads
        // it, through the save's writer; none: no cues.
        return sharedOneLibraryWriter(ctx, catalogPath).analysisFileCuesOf(std::stoll(row.sourceId)).value_or(
            std::vector<domain::CuePoint>{});
    }
    throw std::runtime_error("unknown library format " + row.format);
}

namespace
{

// By the set's normalizedPathKey.
struct CuesBeforePutBack
{
    struct Set
    {
        std::vector<domain::CuePoint> cues;
        std::vector<domain::CuePoint> onStick;
        bool extGone = false;
    };
    std::map<std::string, Set> sets;
};
constexpr const char *CuesBeforePutBackKey = "cue-origins:before-put-back";

}  // namespace

void noteCuesBeforePutBack(SaveContext &ctx, const std::string &analyzePath, std::vector<domain::CuePoint> cues,
                           std::vector<domain::CuePoint> onStick, bool extGone)
{
    ctx.sharedForWholeSave<CuesBeforePutBack>(CuesBeforePutBackKey, [] { return std::make_unique<CuesBeforePutBack>(); })
        .sets[application::normalizedPathKey(analyzePath)] = {std::move(cues), std::move(onStick), extGone};
}

std::optional<std::vector<domain::CuePoint>> cuesOnStickNow(SaveContext &ctx, const std::string &catalogPath,
                                                            const domain::Track &row,
                                                            infrastructure::engine::LibdjinteropEngineCueWriter *engine)
{
    namespace rb = infrastructure::rekordbox;
    if (row.format == "engine") {
        if (!engine) {
            throw std::runtime_error("no Engine writer to read the row's cues with");
        }
        std::vector<domain::CuePoint> cues = cuesForRecord(ctx, catalogPath, row, engine);
        infrastructure::engine::shiftCuePositions(cues, engine->storedCuesShiftMs(row.sourceId));
        return cues;
    }
    std::string analyzePath = row.analysisFile;
    if (row.format == "rekordbox") {
        const auto *pathIndex = sharedAnlzPathIndex(ctx, QString::fromStdString(catalogPath));
        const auto trackId = static_cast<std::uint32_t>(std::stoul(row.sourceId));
        analyzePath = (pathIndex ? pathIndex->pathFor(trackId) : rb::findAnlzPathForTrackId(catalogPath, trackId))
                          .value_or(std::string());
    }
    if (analyzePath.empty()) {
        return std::nullopt;
    }
    if (auto *putBack = ctx.sharedForWholeSaveIfPresent<CuesBeforePutBack>(CuesBeforePutBackKey)) {
        if (const auto was = putBack->sets.find(application::normalizedPathKey(analyzePath)); was != putBack->sets.end()) {
            return was->second.onStick;
        }
    }
    try {
        bool damaged = false;
        auto cues = rb::readAnalysisFileCues(*rb::anlzSourceForPioneerRoot(catalogPath), analyzePath, nullptr, &damaged);
        return damaged ? std::nullopt : std::move(cues);
    } catch (const rb::AnalysisFileUnreadable &) {
        return std::nullopt;
    }
}

void recordCueWrite(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    std::vector<domain::CuePoint> after, const std::string &movedBy,
                    infrastructure::engine::LibdjinteropEngineCueWriter *engine, CueListTimeline timeline,
                    const domain::BackedUpCueOrigins *backedUp,
                    const std::optional<std::vector<domain::CuePoint>> *datAtBackup,
                    const std::string &datAtBackupFile)
{
    // Every change records before it writes, in every library it writes: the
    // place to refuse cues read at a guess, and those Engine could not place
    // (#433).
    requirePlacedCues(ctx, catalogPath, row, after);
    if (engine && row.format == "engine" && !after.empty()) {
        engine->requireCueRate(row.sourceId);
    }
    std::vector<domain::CuePoint> before = cuesForRecord(ctx, catalogPath, row, engine);
    // A row handed over without its analysis file (another catalog's row
    // stood for it) is named by the one its catalog gives it: the lines
    // are that cue list's.
    domain::Track named = row;
    if (named.analysisFile.empty() && named.format == "rekordbox") {
        named.analysisFile = rowsForRecord<infrastructure::rekordbox::KaitaiRekordboxReader>(ctx, row.format, catalogPath)
                                 .rowOf(row.sourceId).analysisFile;
    } else if (named.analysisFile.empty() && named.format == "onelibrary") {
        named.analysisFile =
            sharedOneLibraryWriter(ctx, catalogPath).analysisPathOf(std::stoll(row.sourceId)).value_or(std::string());
    }
    if (row.format != "engine") {
        // Once: after this write the files hold what was written.
        if (auto *putBack = ctx.sharedForWholeSaveIfPresent<CuesBeforePutBack>(CuesBeforePutBackKey)) {
            if (auto was = putBack->sets.extract(application::normalizedPathKey(named.analysisFile))) {
                const auto &set = was.mapped();
                const bool sameDat = datAtBackup && *datAtBackup && application::samePath(datAtBackupFile, named.analysisFile);
                before = set.extGone && sameDat ? domain::placesBeforeByDat(after, set.onStick, **datAtBackup)
                             : std::move(was.mapped().cues);
            }
        }
    }
    if (row.format == "engine" && timeline == CueListTimeline::Rekordbox) {
        if (!engine) {
            throw std::runtime_error("no Engine writer to say the file's shift");
        }
        after = onEngineTimeline(std::move(after), engine->cueTimelineShiftMs(row.sourceId));
    }
    recordCueMoves(ctx, catalogPath, named, cueOriginsLibraryOf(named.format, named.analysisFile), before, after, movedBy,
                   domain::CueOriginLines::StartNew, backedUp);
}

void sayOriginsNotRecorded(SaveContext &ctx, const std::string &label, const domain::Track &row, const std::exception &e)
{
    const QString title = QString::fromStdString(row.title.empty() ? row.filename : row.title);
    ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: where its cue points were first could not be "
                                      "recorded.").arg(title));
    ctx.log().record(label + ": left \"" + row.title + "\" (" + row.format + ", id=" + row.sourceId
                     + ") alone: its cue origins could not be recorded: " + e.what());
}

}  // namespace seabass::gui
