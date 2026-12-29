// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/moved_tag_links.hpp"

#include <QString>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <set>
#include <stdexcept>

#include "gui/edit/save_context.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace
{

using infrastructure::rekordbox::PdbRowWriter;
using infrastructure::rekordbox::TagLinksUnknown;

// Each removed row with the one that stays, none for a deleted track; in the
// order of the save, so a row given tags can pass them on or be deleted.
using TagLinkSteps = std::vector<std::pair<std::uint32_t, std::optional<std::uint32_t>>>;

// One save's moves in one exportExt.pdb.
struct TagLinkMoves
{
    std::string file;
    bool there = false;
    // Why nothing can be moved in it, for the log; empty when it can.
    std::string unusable;
    // What it held when `tagged` was read.
    infrastructure::hashing::Sha256Digest asRead{};
    std::set<std::uint32_t> tagged;
    TagLinkSteps landed;
    // Of the rows the change running now deleted.
    TagLinkSteps deleting;
    bool backedUp = false;
};

// Refused before anything is changed in the copy read.
void requireReadable(PdbRowWriter &writer)
{
    if (!writer.readsBackAsItCame()) {
        throw TagLinksUnknown(writer.commitRefusal());
    }
}

void sayNotMoved(SaveContext &ctx, const TagLinkSteps &steps, const QString &why)
{
    const auto deleted = std::count_if(steps.begin(), steps.end(), [](const auto &step) { return !step.second; });
    if (deleted > 0) {
        // Nobody knows whether they had any when the file does not read.
        ctx.addSummaryNote(QStringLiteral("Any My Tags of what you deleted are still in exportExt.pdb, a file some players "
                                          "read them from: %1. The deleting itself worked, and the next export from "
                                          "rekordbox writes that file anew.")
                               .arg(why));
    }
    if (deleted == static_cast<std::ptrdiff_t>(steps.size())) {
        return;
    }
    ctx.addSummaryNote(QStringLiteral("The My Tags of the removed entries could not be given to the ones that were kept "
                                      "in exportExt.pdb, a file some players read them from: %1. Everything else was "
                                      "saved. Those players find the tags again after the next export from rekordbox.")
                           .arg(why));
}

void moveLanded(SaveContext &ctx, TagLinkMoves &moves)
{
    // A save that failed is put back whole.
    if (ctx.saveFailed() || moves.landed.empty() || !moves.there) {
        return;
    }
    const QString asItWas = QStringLiteral("it is damaged or in a form Seabass does not know, so it was left as it was");
    if (!moves.unusable.empty()) {
        ctx.log().record("my tags: exportExt.pdb left as it was: " + moves.unusable);
        sayNotMoved(ctx, moves.landed, asItWas);
        return;
    }
    if (!moves.backedUp) {
        return;  // no removed row has a tag
    }
    const auto leaveToOthers = [&ctx, &moves] {
        ctx.noteFoundAnothers(moves.file);
        ctx.log().record("my tags: exportExt.pdb left as it is: another program changed it during the save");
        sayNotMoved(ctx, moves.landed, QStringLiteral("another program changed it during the save, so it was left as it is"));
    };
    if (ctx.changedByOthers(moves.file)) {
        leaveToOthers();
        return;
    }
    try {
        PdbRowWriter writer(moves.file, PdbRowWriter::Format::ExportExt);
        // Its track ids may be another export's by now.
        if (writer.digestAsRead() != moves.asRead) {
            leaveToOthers();
            return;
        }
        requireReadable(writer);
        const std::size_t changed = writer.moveTagLinks(moves.landed);
        if (changed == 0) {
            return;
        }
        if (!writer.commit()) {
            throw std::runtime_error(writer.commitRefusal());
        }
        ctx.log().record("my tags: exportExt.pdb: " + std::to_string(changed)
                         + " tag(s) of removed rows moved to the rows that stay, or taken out where those have them or none stays");
    } catch (const TagLinksUnknown &e) {
        ctx.log().record(std::string("my tags: exportExt.pdb left as it was: ") + e.what());
        sayNotMoved(ctx, moves.landed, asItWas);
    } catch (const std::exception &e) {
        ctx.log().record(std::string("my tags: exportExt.pdb not written: ") + e.what());
        sayNotMoved(ctx, moves.landed, QStringLiteral("it could not be written to the stick, and is as it was"));
    }
}

TagLinkMoves &movesFor(SaveContext &ctx, const std::string &pioneerRoot)
{
    const std::string key = "moved-tag-links:" + pioneerRoot;
    return ctx.sharedForWholeSave<TagLinkMoves>(key, [&ctx, &key, &pioneerRoot] {
        auto moves = std::make_unique<TagLinkMoves>();
        const std::filesystem::path path = pathFromUtf8(pioneerRoot) / "rekordbox" / "exportExt.pdb";
        moves->file = pathToUtf8(path);
        moves->there = !infrastructure::lookAt(path).notThere();
        if (moves->there) {
            try {
                PdbRowWriter writer(moves->file, PdbRowWriter::Format::ExportExt);
                requireReadable(writer);
                moves->tagged = writer.taggedTracks();
                moves->asRead = writer.digestAsRead();
            } catch (const std::exception &e) {
                moves->unusable = *e.what() ? e.what() : "it does not read";
            }
        }
        // Rows are gone whenever their change was not rolled back, also when
        // it counts as skipped: Browse's deletes all run in the first one,
        // whose own track may have been gone before.
        ctx.onChangeEnd([&ctx, key](bool landed) {
            if (auto *save = ctx.sharedForWholeSaveIfPresent<TagLinkMoves>(key)) {
                if (landed) {
                    save->landed.insert(save->landed.end(), save->deleting.begin(), save->deleting.end());
                }
                save->deleting.clear();
            }
        });
        // After every library is on the stick, OneLibrary's scratch copy too:
        // one that did not get there sends the save back, and this then
        // writes nothing.
        ctx.onLibrariesCommitted([&ctx, key](bool) {
            if (auto *landed = ctx.sharedForWholeSaveIfPresent<TagLinkMoves>(key)) {
                moveLanded(ctx, *landed);
            }
        });
        return moves;
    });
}

std::optional<std::uint32_t> rowId(const std::string &id)
{
    try {
        return static_cast<std::uint32_t>(std::stoul(id));
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

bool isTagged(const TagLinkMoves &moves, const std::string &id)
{
    const auto row = rowId(id);
    return row && moves.tagged.contains(*row);
}

void backUpIfTagged(SaveContext &ctx, TagLinkMoves &moves, const TagLinkSteps &steps, const std::string &label)
{
    if (std::any_of(steps.begin(), steps.end(), [&](const auto &step) { return moves.tagged.contains(step.first); })) {
        ctx.backupOnce(moves.file, label);
        moves.backedUp = true;
    }
}

}  // namespace

std::optional<std::string> tagFileToBackup(SaveContext &ctx, const std::string &pioneerRoot,
                                           const std::vector<std::string> &removedIds)
{
    const TagLinkMoves &moves = movesFor(ctx, pioneerRoot);
    if (std::any_of(removedIds.begin(), removedIds.end(), [&](const std::string &id) { return isTagged(moves, id); })) {
        return moves.file;
    }
    return std::nullopt;
}

void moveTagLinksAtTheEnd(SaveContext &ctx, const std::string &pioneerRoot,
                          const std::vector<std::pair<std::string, std::string>> &removedToKept,
                          const std::string &label)
{
    TagLinkMoves &moves = movesFor(ctx, pioneerRoot);
    if (!moves.there) {
        return;
    }
    TagLinkSteps steps;
    for (const auto &[removed, kept] : removedToKept) {
        const auto from = rowId(removed);
        const auto to = rowId(kept);
        if (from && to && *from != *to) {
            steps.emplace_back(*from, *to);
        }
    }
    if (steps.empty()) {
        return;
    }
    backUpIfTagged(ctx, moves, steps, label);
    ctx.onThisChangeEnd([&moves, steps = std::move(steps)](bool done) {
        if (done) {
            moves.landed.insert(moves.landed.end(), steps.begin(), steps.end());
        }
    });
}

void removeTagLinksAtTheEnd(SaveContext &ctx, const std::string &pioneerRoot, const std::set<std::uint32_t> &removedIds,
                            const std::string &label)
{
    TagLinkMoves &moves = movesFor(ctx, pioneerRoot);
    if (!moves.there) {
        return;
    }
    TagLinkSteps steps;
    for (const std::uint32_t id : removedIds) {
        steps.emplace_back(id, std::nullopt);
    }
    backUpIfTagged(ctx, moves, steps, label);
    moves.deleting.insert(moves.deleting.end(), steps.begin(), steps.end());
}

}  // namespace seabass::gui
