// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/repair_artwork_change.hpp"

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/artwork_rescue_sources.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <filesystem>
#include <map>
#include <stdexcept>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace seabass::gui
{

namespace
{
constexpr const char *Format = "engine";
constexpr const char *Label = "artwork-repair";

// The library's own database, under the path the page already holds (the
// "Engine Library" folder itself, not the stick root). Through
// FormatWriteSession, so this is the same spelling the save's redirect is
// keyed on rather than a fourth hand-built copy of the path.
std::string databaseOf(const QString &enginePath)
{
    return FormatWriteSession::databaseFileFor(Format, enginePath.toStdString());
}

// The cover rows each change of this save removed, and the files under
// Artwork/ it could not remove, by change id, said once the save has
// landed: counted from the changes that are on the stick then, so a change
// rolled back takes its part out of the count with it.
struct LeftRowsTally
{
    std::map<QString, int> rows;
    std::map<QString, std::vector<std::string>> filesNotRemoved;
    // The images that opened but did not read whole (#296), by change id:
    // one counted note for all of them, not a sentence a track.
    std::map<QString, std::string> imagesNotReadWhole;
};

// How many of the images that did not read whole the summary names; the
// log names every one.
constexpr int ImagesNotReadWholeNamed = 20;

QString imagesNotReadWholeNote(const QStringList &images)
{
    const int count = static_cast<int>(images.size());
    const QStringList named = images.mid(0, ImagesNotReadWholeNamed);
    QString note = count == 1
        ? QStringLiteral("1 cover image could not be read whole, so its track keeps the cover it had: %1.")
              .arg(named.front())
        : QStringLiteral("%1 cover images could not be read whole, so their tracks keep the covers they had%2: %3.")
              .arg(count)
              .arg(count > named.size()
                       ? QStringLiteral(" (the first %1 named here, every one in the log)").arg(named.size())
                       : QString())
              .arg(named.join(QStringLiteral(", ")));
    return note
        + QStringLiteral(" A stick that reads short may be damaged: check it, then press Fix Cover Art again.");
}

LeftRowsTally &leftRowsTally(SaveContext &ctx)
{
    // Held by the hook as well as by the save: a save that goes back whole
    // clears its shared resources before the after-commit hooks run.
    using Held = std::shared_ptr<LeftRowsTally>;
    bool created = false;
    Held &tally = ctx.sharedForWholeSave<Held>("artwork-repair:left-rows", [&]() {
        created = true;
        return std::make_unique<Held>(std::make_shared<LeftRowsTally>());
    });
    if (created) {
        ctx.onAfterCommit([&ctx, counted = tally](const SaveContext::AfterCommit &after) {
            int total = 0;
            QStringList notRemoved;
            for (const QString &applied : after.appliedIds) {
                if (const auto it = counted->rows.find(applied); it != counted->rows.end()) {
                    total += it->second;
                }
                if (const auto it = counted->filesNotRemoved.find(applied); it != counted->filesNotRemoved.end()) {
                    for (const std::string &file : it->second) {
                        notRemoved << QString::fromStdString(file);
                    }
                }
            }
            if (total > 0) {
                ctx.addSummaryInfo(QStringLiteral("Removed %1 cover row(s) that no track used any more.").arg(total),
                                   total == 1 ? QStringLiteral("1 unused cover row removed")
                                              : QStringLiteral("%1 unused cover rows removed").arg(total));
            }
            QStringList notReadWhole;
            for (const QString &applied : after.appliedIds) {
                if (const auto it = counted->imagesNotReadWhole.find(applied);
                    it != counted->imagesNotReadWhole.end()) {
                    notReadWhole << QString::fromStdString(it->second);
                }
            }
            if (!notReadWhole.isEmpty()) {
                // Said with the summary, not only in the log: the stick
                // may be failing, and the user is the one who can check it.
                ctx.addSummaryNote(imagesNotReadWholeNote(notReadWhole));
            }
            if (!notRemoved.isEmpty()) {
                ctx.addSummaryNote(QStringLiteral("Could not remove %1 cover file(s) that no row names any more: %2.")
                                       .arg(notRemoved.size())
                                       .arg(notRemoved.join(QStringLiteral(", "))));
            }
        });
    }
    return *tally;
}
}  // namespace

RepairArtworkChange::RepairArtworkChange(QString enginePath, infrastructure::engine::ArtworkEntry entry,
                                         int itemCountHint, bool declaresDatabase,
                                         std::shared_ptr<ArtworkRescueSources> rescue)
    : m_enginePath(std::move(enginePath))
    , m_entry(std::move(entry))
    , m_itemCountHint(itemCountHint)
    , m_declaresDatabase(declaresDatabase)
    , m_rescue(std::move(rescue))
{
}

QString RepairArtworkChange::idFor(std::int64_t trackId)
{
    return QStringLiteral("artwork:engine:%1").arg(trackId);
}

QString RepairArtworkChange::id() const
{
    return idFor(m_entry.trackId);
}

QString RepairArtworkChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RepairArtworkChange::description() const
{
    const QString title = QString::fromStdString(m_entry.title);
    return QStringLiteral("Give %1 cover art a player can find")
        .arg(title.isEmpty() ? QStringLiteral("track %1").arg(m_entry.trackId) : QStringLiteral("\"%1\"").arg(title));
}

QString RepairArtworkChange::unit() const
{
    return QStringLiteral("tracks");
}

QString RepairArtworkChange::verb() const
{
    return QStringLiteral("repaired");
}

QStringList RepairArtworkChange::formatsTouched() const
{
    return {QStringLiteral("engine")};
}

std::vector<BackupTarget> RepairArtworkChange::filesToBackup(SaveContext &) const
{
    // Declared once for the batch, by its first change.
    //
    // This list feeds two things. backupAllNow() makes the user-facing
    // backup, and folds every request under one label into one record, so
    // naming the database a thousand times adds nothing there. But
    // beginChange() also takes a whole-file checkpoint copy of everything
    // declared, per change, and endChange() throws it away again -- so a
    // thousand tracks meant a thousand sequential copies of m.db through
    // the temporary directory, which is RAM-backed here. On the stick this
    // was written for that is gigabytes of copying to protect a file that
    // does not need it.
    //
    // It does not need it because each track's rows are written inside
    // their own transaction and rolled back on any error (see
    // repairArtwork), so there is no half-written database for a
    // checkpoint to put back. What a failed change does need taken out is
    // the image file it copied, and that is protected per change through
    // beforeWrite -> protectForThisChange, not through this list.
    if (!m_declaresDatabase) {
        return {};
    }
    return {{databaseOf(m_enginePath), Label}};
}

void RepairArtworkChange::imagesForEngineDatabase(std::map<std::string, std::uint64_t> &images) const
{
    // As repairArtwork() decides it: into the track's own row where that keeps
    // an image, or into a row two tracks may share where the library does.
    const bool ownRow = m_entry.storage == infrastructure::engine::ArtworkStorage::InDatabaseUnreadable;
    if (!ownRow && !m_entry.libraryCoversInDatabase.value_or(true)) {
        return;
    }
    if (m_entry.imageOnStick.empty()) {
        if (m_entry.otherSource && m_rescue) {
            images[id().toStdString()] = m_rescue->bytesFound(m_entry.trackId);
        }
        return;
    }
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(pathFromUtf8(m_entry.imageOnStick), ec);
    if (!ec) {
        images[ownRow ? id().toStdString() : m_entry.imageOnStick] = size;
    }
}

namespace
{
// The images of a save through a scratch copy, written unflushed and made
// durable together before the copy goes onto the stick. Per image, the
// durable write cost a flush of the file, a rename and a flush of Artwork/:
// about 32 of a 100 second 1,467 track repair with the temporary folder on
// a disk. `landed`: how many of them belong to changes that landed; a
// change rolled back takes the ones it wrote away again.
struct DeferredImages
{
    infrastructure::DeferredDurableWrites writes;
    std::size_t landed = 0;
};

infrastructure::DeferredDurableWrites &deferredImages(SaveContext &ctx)
{
    // Held by the hooks as well as by the save, like the tally above.
    using Held = std::shared_ptr<DeferredImages>;
    bool created = false;
    Held &images = ctx.sharedForWholeSave<Held>("artwork-repair:images", [&]() {
        created = true;
        return std::make_unique<Held>(std::make_shared<DeferredImages>());
    });
    if (created) {
        ctx.onChangeEnd([held = images](bool landed) {
            if (landed) {
                held->landed = held->writes.size();
            } else {
                held->writes.keepFirst(held->landed);
            }
        });
        // Before any scratch copy is committed: the copy names these
        // images, so they are on the stick whole first, or the save fails
        // and nothing is committed. A failed save takes its temps away.
        ctx.onFinishFirst([&ctx, held = images](bool) {
            if (ctx.saveFailed()) {
                held->writes.discard();
                return;
            }
            std::string error;
            if (!held->writes.commit(error)) {
                ctx.log().record("artwork: " + error);
                throw std::runtime_error(error);
            }
        });
    }
    return images->writes;
}
}  // namespace

ChangeOutcome RepairArtworkChange::apply(SaveContext &ctx)
{
    // The one write session for this database and save: the first track
    // decides whether the run goes through a scratch copy, and the rest
    // write the same one. Its commit puts the copy back on the stick.
    FormatWriteSession &session =
        sharedFormatWriteSession(ctx, Format, m_enginePath.toStdString(), m_itemCountHint, Label);
    const std::string database = FormatWriteSession::databaseFileFor(Format, session.writeRoot());

    // Each image is copied into the library before its row is written, so
    // a save that fails afterwards takes the files back out with the rest.
    // The images are not redirected: they are new files under Artwork/, on
    // the stick, not the database the scratch copy stands in for.
    //
    // The row the track leaves goes in the same transaction once nothing
    // uses it (#120), and a file only that row named is backed up into
    // this save's record first, so Undo puts it back with the database.
    infrastructure::engine::LeftArtworkRows leftRows;
    leftRows.remove = true;
    leftRows.beforeRemove = [&ctx](const std::string &file) { ctx.backupOnce(file, Label); };
    //
    // Through a scratch copy, nothing on the stick names an image before
    // the copy is committed, so the images wait for that too (above).
    const auto repair = infrastructure::engine::repairArtwork(
        m_enginePath.toStdString(), {m_entry}, [&ctx](const std::string &file) { ctx.protectForThisChange(file); },
        database, m_rescue ? m_rescue->reader() : infrastructure::engine::ArtworkSourceReader{}, leftRows,
        session.usesScratch() ? &deferredImages(ctx) : nullptr);
    if (!repair.error.empty()) {
        return ChangeOutcome::failure(QString::fromStdString(repair.error));
    }
    if (repair.rowsRemoved > 0) {
        leftRowsTally(ctx).rows[id()] += repair.rowsRemoved;
        ctx.log().record("artwork: removed " + std::to_string(repair.rowsRemoved)
                         + " cover row(s) no track uses any more, left by track " + std::to_string(m_entry.trackId)
                         + ", and " + std::to_string(repair.filesRemoved.size()) + " file(s) only they named");
    }
    if (!repair.filesNotRemoved.empty()) {
        auto &files = leftRowsTally(ctx).filesNotRemoved[id()];
        files.insert(files.end(), repair.filesNotRemoved.begin(), repair.filesNotRemoved.end());
    }
    for (const std::string &file : repair.filesNotRemoved) {
        ctx.log().record("artwork: could not remove " + file + ", which no cover row names any more");
    }
    if (repair.repaired == 0) {
        // This one track could not be given art. That is a skip, not a
        // failure -- and not a success, which the summary would count as a
        // repair: a failed change stops the whole save (save_loop.cpp
        // breaks on the first one), so failing here would mean one
        // unreadable cover among a thousand abandoned the other nine
        // hundred and ninety-nine -- while repairArtwork's own comment
        // says a cover is not worth failing a save for. A real write or
        // database error is a different thing and came back above, as an
        // error string.
        //
        // All of these are rare by construction: the audit only offers a
        // track whose image is on this stick and reads as a JPEG or a PNG,
        // so each of these means something changed underneath the page
        // since it was scanned -- and the page rescans after the save, so
        // the track shows up as still unrepaired rather than vanishing
        // from the report.
        const std::string source =
            m_entry.imageOnStick.empty() ? std::string("the image from the track's tags or a stick backup")
                                         : m_entry.imageOnStick;
        std::string why;
        if (!repair.imagesNotReadWhole.empty()) {
            why = repair.imagesNotReadWhole.front().image + " could not be read whole ("
                + repair.imagesNotReadWhole.front().why + "), so it keeps the cover it had";
        } else if (repair.failedReads > 0) {
            why = "the database could not be read to check it (" + repair.failureReasons.front() + ")";
        } else if (repair.tracksNoLongerThere > 0) {
            why = "the track is no longer in the library";
        } else if (repair.keptInDatabase > 0) {
            why = "its art row keeps the image in the database";
        } else if (repair.noLongerInDatabase > 0) {
            why = "its art row no longer keeps its image in the database";
        } else if (repair.notAnImage > 0) {
            why = source + " is not a JPEG or a PNG";
        } else {
            why = source + " could not be read";
        }
        ctx.log().record("artwork: skipped track " + std::to_string(m_entry.trackId) + ": " + why);
        if (!repair.imagesNotReadWhole.empty()) {
            // Counted into one note once the save has landed (#296).
            leftRowsTally(ctx).imagesNotReadWhole[id()] = repair.imagesNotReadWhole.front().image;
        }
        return ChangeOutcome::skip();
    }
    session.noteItemApplied();
    ctx.log().record("artwork: gave track " + std::to_string(m_entry.trackId)
                     + " cover art Engine can find, " + std::to_string(repair.filesWritten.size())
                     + " image(s) copied into the library");
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> RepairArtworkChange::rowsByNumber() const
{
    return {{"engine", m_enginePath.toStdString(), std::to_string(m_entry.trackId), m_entry.trackFile}};
}

}  // namespace seabass::gui
