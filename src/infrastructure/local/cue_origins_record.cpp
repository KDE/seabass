// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/cue_origins_record.hpp"

#include <chrono>
#include <cstdint>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_origins.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace
{

std::string withoutLeadingSlashes(std::string path)
{
    while (!path.empty() && (path.front() == '/' || path.front() == '\\')) {
        path.erase(path.begin());
    }
    return path;
}

}  // namespace

std::string cueOriginsKeyOf(const std::string &catalogPath, const domain::Track &row)
{
    if (catalogPath.empty()) {
        return {};
    }
    const std::string stickRoot = paths::normalStickRootForCatalogPath(catalogPath);
    if (!row.filePath.empty()) {
        if (const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot); !relative.empty()) {
            return application::normalizedPathKey(relative);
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

std::string cueOriginsFileOf(const std::string &catalogPath, const domain::Track &row)
{
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    if (key.empty()) {
        return {};
    }
    const std::string stickRoot = paths::normalStickRootForCatalogPath(catalogPath);
    return pathToUtf8(cueOriginsFile(pathFromUtf8(stickRoot), key));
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

CueOriginsWritten recordCueMovesNow(const std::string &catalogPath, const domain::Track &row,
                                    const std::vector<domain::CuePoint> &before,
                                    const std::vector<domain::CuePoint> &after, const std::string &movedBy)
{
    using Status = CueOriginsLookup::Status;
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    const std::string library = cueOriginsLibraryOf(row.format, row.analysisFile);
    const std::int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (key.empty()) {
        // No key, so no record can be there: refused only when a cue moves.
        if (domain::withCueMoves(domain::CueOrigins{}, library, before, after, movedBy, now).cues.empty()) {
            return {};
        }
        throw std::runtime_error("the track names neither an audio file nor an analysis file on the stick");
    }
    const std::string stickRoot = paths::normalStickRootForCatalogPath(catalogPath);
    StickCueOriginsStore store(pathFromUtf8(stickRoot));
    const std::filesystem::path file = cueOriginsFile(pathFromUtf8(stickRoot), key);
    const StickCueOriginsStore::File found = store.load(file);
    if (found.status == Status::Blocked || found.status == Status::Unreadable) {
        throw std::runtime_error(found.error);
    }
    const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot);
    domain::CueOrigins record{key, relative.empty() ? row.analysisFile : "/" + relative, {}};
    const CueOriginsLookup lookup = found.status == Status::Found ? lookupCueOrigins(found.content, key) : CueOriginsLookup{};
    if (lookup.status == Status::Found) {
        record = lookup.record;
    } else if (lookup.status == Status::Damaged) {
        throw std::runtime_error(pathToUtf8(file) + " cannot be read: " + lookup.error);
    } else if (const std::string earlier = earlierCueOriginsKey(key); !earlier.empty()) {
        // Kept by a Seabass before 2fc51b528 under the name's old key, in
        // that key's file (#487): gone on from, and left there, under a key
        // only looked at where today's has no record. A save takes it away.
        const StickCueOriginsStore::File there = store.load(cueOriginsFile(pathFromUtf8(stickRoot), earlier));
        if (there.status == Status::Found) {
            if (CueOriginsLookup before = lookupCueOrigins(there.content, earlier); before.status == Status::Found) {
                record.cues = std::move(before.record.cues);
            }
        }
    }
    const domain::CueOrigins updated = domain::withCueMoves(record, library, before, after, movedBy, now);
    if (updated == record) {
        return {};
    }
    CueOriginsWritten written{pathToUtf8(file), found.status == Status::Found, found.bytes};
    // Both places of a cue that had a line already, should the sync stop
    // before it writes the cue (cueOriginsAhead()).
    store.write(file, StickCueOriginsStore::Update{{domain::cueOriginsAhead(record, updated)}, {}, {}, {}});
    return written;
}

void putBackCueOrigins(const CueOriginsWritten &written)
{
    if (written.file.empty()) {
        return;
    }
    if (written.existed) {
        if (!writeFileDurablyAtomic(written.file, written.bytes)) {
            throw std::runtime_error("could not put back " + written.file);
        }
        return;
    }
    std::error_code ec;
    std::filesystem::remove(pathFromUtf8(written.file), ec);
    if (ec) {
        throw std::runtime_error("could not take away " + written.file + ": " + ec.message());
    }
}

std::string settleCueOriginsAfterFailedWrite(
    const CueOriginsWritten &written, const std::string &catalogPath, const domain::Track &row,
    const std::vector<domain::CuePoint> &before,
    const std::function<std::optional<std::vector<domain::CuePoint>>()> &readAgain, const std::string &movedBy)
{
    if (written.file.empty()) {
        return {};
    }
    std::optional<std::vector<domain::CuePoint>> landed;
    try {
        landed = readAgain();
    } catch (const std::exception &e) {
        return std::string("the row could not be read again: ") + e.what();
    }
    if (!landed) {
        return "the row could not be read again";
    }
    using Status = CueOriginsLookup::Status;
    const std::string key = cueOriginsKeyOf(catalogPath, row);
    const std::string stickRoot = paths::normalStickRootForCatalogPath(catalogPath);
    const std::string relative = application::stickRelativePathOf(row.filePath, stickRoot);
    domain::CueOrigins record{key, relative.empty() ? row.analysisFile : "/" + relative, {}};
    if (written.existed) {
        const CueOriginsLookup lookup = lookupCueOrigins(parseCueOriginsFile(written.bytes), key);
        if (lookup.status == Status::Found) {
            record = lookup.record;
        } else if (lookup.status == Status::Damaged) {
            throw std::runtime_error(written.file + " cannot be read: " + lookup.error);
        }
    }
    const std::int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const domain::CueOrigins settled =
        domain::withCueMoves(record, cueOriginsLibraryOf(row.format, row.analysisFile), before, *landed, movedBy, now);
    if (settled == record) {
        // The row as it was: the file as it was (or none, when it was new).
        putBackCueOrigins(written);
        return {};
    }
    StickCueOriginsStore(pathFromUtf8(stickRoot))
        .writeWhole(pathFromUtf8(written.file), cueOriginsFileWith(written.existed ? written.bytes : std::string(), settled));
    return {};
}

}  // namespace seabass::infrastructure::local
