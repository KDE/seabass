// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The save loop every LibraryEditSession runs: applies staged changes in
// order, stops between them on cancel or failure, runs the finish hooks
// regardless, and reports exactly which changes landed.

#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <thread>
#include <map>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

#include "engine_information_fixture.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::application::CancellationToken;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

enum class Behavior
{
    Ok,
    Skip,
    LeaveAlone,
    LeaveAloneAndCancel,
    SkipChanged,
    LeaveAloneChanged,
    DamagedRow,
    DamagedRowAndCancel,
    Fail,
    Throw,
    CancelDuringApply
};

struct Log
{
    QStringList applied;
    QStringList statuses;
};

class FakeChange : public PendingChange
{
public:
    FakeChange(QString id, Behavior behavior, Log &log, std::function<void(SaveContext &)> extra = {})
        : m_id(std::move(id)), m_behavior(behavior), m_log(log), m_extra(std::move(extra))
    {
    }

    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }

    ChangeOutcome apply(SaveContext &ctx) override
    {
        if (m_extra) {
            m_extra(ctx);
        }
        switch (m_behavior) {
        case Behavior::Fail:
            return ChangeOutcome::failure("nope");
        case Behavior::Throw:
            throw std::runtime_error("boom");
        case Behavior::CancelDuringApply:
            const_cast<CancellationToken &>(ctx.cancel()).cancel();
            break;
        case Behavior::Skip:
            return ChangeOutcome::skip();
        case Behavior::LeaveAloneAndCancel:
            const_cast<CancellationToken &>(ctx.cancel()).cancel();
            return ChangeOutcome::leaveAlone();
        case Behavior::LeaveAlone:
            return ChangeOutcome::leaveAlone();
        case Behavior::DamagedRowAndCancel:
            const_cast<CancellationToken &>(ctx.cancel()).cancel();
            throw seabass::infrastructure::engine::DamagedEngineRowError("row 7: quickCues is damaged");
        case Behavior::SkipChanged:
            return ChangeOutcome::skip(LeftAloneReason::ChangedSinceStaged);
        case Behavior::LeaveAloneChanged:
            return ChangeOutcome::leaveAlone(LeftAloneReason::ChangedSinceStaged);
        case Behavior::DamagedRow:
            throw seabass::infrastructure::engine::DamagedEngineRowError("row 7: quickCues is damaged");
        case Behavior::Ok:
            break;
        }
        m_log.applied << m_id;
        return ChangeOutcome::success();
    }

private:
    QString m_id;
    Behavior m_behavior;
    Log &m_log;
    std::function<void(SaveContext &)> m_extra;
};

// A FakeChange that is one piece of a larger unit (PendingChange::unitKeys()).
class UnitPiece : public FakeChange
{
public:
    UnitPiece(QString id, QStringList units, Behavior behavior, Log &log,
              std::function<void(SaveContext &)> extra = {})
        : FakeChange(std::move(id), behavior, log, std::move(extra)), m_units(std::move(units))
    {
    }
    QStringList unitKeys() const override { return m_units; }

private:
    QStringList m_units;
};

// A FakeChange that reads the stick again before Save (#424) and counts
// it; `cancels` cancels the save while it reads.
class ChecksBeforeSave : public FakeChange
{
public:
    ChecksBeforeSave(QString id, bool cancels, int &checks, Log &log)
        : FakeChange(std::move(id), Behavior::Ok, log), m_cancels(cancels), m_checks(checks)
    {
    }
    bool looksAtStickBeforeSave() const override
    {
        return true;
    }
    void beforeSave(SaveContext &ctx) override
    {
        ++m_checks;
        if (m_cancels) {
            const_cast<CancellationToken &>(ctx.cancel()).cancel();
        }
    }

private:
    bool m_cancels;
    int &m_checks;
};

struct Counter
{
    int created = 0;
    int uses = 0;
};

// Every announcement a save makes, for #58: one operation, one bar.
class RecordingReporter : public seabass::application::ProgressReporter
{
public:
    std::vector<std::pair<std::string, size_t>> starts;
    std::vector<size_t> ticks;
    int finishes = 0;
    void start(const std::string &label, size_t total) override { starts.emplace_back(label, total); }
    void tick(size_t current) override { ticks.push_back(current); }
    void finish() override { ++finishes; }
    void warn(const std::string &) override {}
};

// A change that names files for the up-front backup.
class BacksUpFiles : public PendingChange
{
public:
    BacksUpFiles(QString id, std::vector<std::string> files, QString playlist = {}, std::string label = "test")
        : m_id(std::move(id)), m_files(std::move(files)), m_playlist(std::move(playlist)), m_label(std::move(label))
    {
    }
    QString id() const override { return m_id; }
    QString playlistEdited() const override { return m_playlist; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_files) {
            targets.push_back({file, m_label});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    QString m_id;
    std::vector<std::string> m_files;
    QString m_playlist;
    std::string m_label;
};

fs::path makeStick(const fs::path &root)
{
    fs::remove_all(root);
    fs::create_directories(root / "PIONEER" / "rekordbox");
    std::ofstream(root / "PIONEER" / "rekordbox" / "export.pdb") << "pdb-bytes";
    return root / "PIONEER";
}

// ---- issue #42: the import counter follows Seabass's own pdb writes ----

// A stick with both libraries: export.pdb whose header carries `sequence`
// (the sixth 32-bit word, where the format keeps it) and an Engine m.db
// whose one Information row, at `rowId`, holds `counter`.
struct TwoCatalogs
{
    fs::path pioneer;
    fs::path engine;
};

TwoCatalogs makeTwoCatalogStick(const fs::path &root, std::uint32_t sequence, std::uint32_t counter, int rowId = 1)
{
    fs::remove_all(root);
    TwoCatalogs stick{root / "PIONEER", root / "Engine Library"};
    fs::create_directories(stick.pioneer / "rekordbox");
    {
        std::ofstream pdb(stick.pioneer / "rekordbox" / "export.pdb", std::ios::binary);
        const std::uint32_t header[6] = {0, 4096, 20, 100, 0, sequence};
        pdb.write(reinterpret_cast<const char *>(header), sizeof header);
        pdb << std::string(4096 - sizeof header, '\0');
    }
    fs::create_directories(stick.engine / "Database2");
    seabass::testing::createEngineInformation(stick.engine / "Database2" / "m.db", counter, rowId);
    return stick;
}

std::uint32_t pdbSequence(const fs::path &pioneer)
{
    std::ifstream in(pioneer / "rekordbox" / "export.pdb", std::ios::binary);
    std::uint32_t header[6] = {};
    in.read(reinterpret_cast<char *>(header), sizeof header);
    return header[5];
}

std::int64_t engineCounter(const fs::path &engine)
{
    return seabass::testing::readEngineImportCounter(engine / "Database2" / "m.db");
}

// Rewrites export.pdb the way every real writer does: through the save's
// shared rekordbox session, into its writeRoot -- a scratch copy when
// the hint is large enough, the stick itself when it is not.
class MovesPdbSequence : public PendingChange
{
public:
    MovesPdbSequence(fs::path pioneer, std::uint32_t to, int itemCountHint, bool *usedScratch = nullptr,
                     std::function<void()> afterWrite = {})
        : m_pioneer(std::move(pioneer)), m_to(to), m_hint(itemCountHint), m_usedScratch(usedScratch),
          m_afterWrite(std::move(afterWrite))
    {
    }
    QString id() const override { return QStringLiteral("cleanup:moves"); }
    QString description() const override { return QStringLiteral("rewrite export.pdb"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {QStringLiteral("rekordbox")}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pathToUtf8(m_pioneer), m_hint, "cleanup");
        if (m_usedScratch != nullptr) {
            *m_usedScratch = session.usesScratch();
        }
        const fs::path pdb = pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb";
        std::fstream out(pdb, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(20);
        out.write(reinterpret_cast<const char *>(&m_to), sizeof m_to);
        out.close();
        session.noteItemApplied();
        if (m_afterWrite) {
            m_afterWrite();
        }
        return ChangeOutcome::success();
    }

private:
    fs::path m_pioneer;
    std::uint32_t m_to;
    int m_hint;
    bool *m_usedScratch;
    std::function<void()> m_afterWrite;
};

}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    fs::path root = seabass::testing::scratchRoot() / "seabass_edit_session_save_loop_test";
    fs::path pioneer = makeStick(root);
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    QString rb = pathToQString(pioneer);

    // 1. Every change applies: all ids reported, hooks ran with ok=true,
    //    the status line named each change.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, [&](const QString &s) { log.statuses << s; }, rb, {});
        bool hookOk = false, hookRan = false;
        ctx.onFinish([&](bool ok) { hookRan = true; hookOk = ok; });
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log),
            std::make_shared<FakeChange>("b", Behavior::Ok, log),
            std::make_shared<FakeChange>("c", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds == (QStringList{"a", "b", "c"}));
        assert(result.error.isEmpty() && !result.cancelled && result.failedId.isEmpty());
        assert(hookRan && hookOk);
        assert(log.statuses.contains("apply b"));
        assert(!log.statuses.contains("Checking what changed on the stick since you chose this")
               && "no change looks at the stick before writing, so the label does not say so (#424)");
        std::cout << "case 1 (all applied) OK\n";
    }

    // 1b. #58: one save, one bar. Three changes backing up three files
    //     between them (one of them twice, counted once) announce ONE
    //     bar whose total is files + items + the commit, and tick it
    //     forward, never back, to exactly that total. Three
    //     announcements used to make the bar fill, empty and fill again.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        const std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const std::string other = pathToUtf8(pioneer / "rekordbox" / "exportExt.pdb");
        std::ofstream(pathFromUtf8(other)) << "ext-bytes";
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<BacksUpFiles>("a", std::vector<std::string>{pdb}),
            std::make_shared<BacksUpFiles>("b", std::vector<std::string>{pdb, other}),
            std::make_shared<FakeChange>("c", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && result.appliedIds.size() == 3);
        assert(progress.starts.size() == 1 && "one operation, one announcement");
        const size_t total = 2 + 3 + 1;
        assert(progress.starts[0].second == total && "files + items + commit");
        assert(progress.finishes == 1);
        assert(!progress.ticks.empty() && progress.ticks.back() == total && "the bar reaches its end");
        for (size_t i = 1; i < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] >= progress.ticks[i - 1] && "and only ever moves forward");
        }
        assert(progress.ticks.front() <= 2 && "the undo copy is the first stretch");
        assert(std::find(progress.ticks.begin(), progress.ticks.end(), size_t(5)) != progress.ticks.end()
               && "the items tick past the files");
        assert(log.statuses.contains("Saving an undo copy") && log.statuses.contains("Committing changes to the stick")
               && "the label names the stretch");
        std::cout << "case 1b (one save, one bar: files + items + commit) OK\n";
    }

    // 1c. #345: the undo copy's stretch of the one bar counts in chunks of
    //     a large file, not one unit per file, so the bar keeps moving
    //     while a big database copies instead of standing still for the
    //     whole of it. A file of 2 MiB + 1 byte is three units; the bar
    //     ticks through them one by one, never past the announced total,
    //     and ends at that total exactly. The items and the commit share
    //     the other half of the bar, so a large copy does not leave them a
    //     sliver at its end. The chunked copy still stores every byte.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        const std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const fs::path big = pioneer / "rekordbox" / "big.db";
        constexpr std::uint64_t chunkBytes = seabass::infrastructure::backup::FilesystemBackupStore::CopyChunkBytes;
        {
            std::ofstream out(big, std::ios::binary | std::ios::trunc);
            // Each chunk its own bytes, so a chunk stored twice or in the
            // wrong place does not pass for the file.
            const std::string first(static_cast<std::size_t>(chunkBytes), 'x');
            const std::string second(static_cast<std::size_t>(chunkBytes), 'z');
            out.write(first.data(), static_cast<std::streamsize>(first.size()));
            out.write(second.data(), static_cast<std::streamsize>(second.size()));
            out.put('y');  // one byte into a third chunk
            assert(out.good());
        }
        const std::string bigPath = pathToUtf8(big);
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<BacksUpFiles>("a", std::vector<std::string>{pdb, bigPath}),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && result.appliedIds == QStringList{"a"});
        // The small pdb is one unit, the big file ceil((2 MiB + 1) / 1 MiB) = 3;
        // the item and the commit get as much again, two steps each.
        const size_t total = (1 + 3) + 2 * (1 + 1);
        assert(progress.starts.size() == 1 && "one operation, one announcement");
        assert(progress.starts[0].second == total && "units, not files, in the total");
        assert(progress.finishes == 1);
        assert(!progress.ticks.empty() && progress.ticks.back() == total && "the bar reaches its end");
        for (size_t i = 1; i < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] >= progress.ticks[i - 1] && "and only ever moves forward");
        }
        for (size_t i = 0; i + 1 < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] < total && "never fills before the end");
        }
        // The middle of the big file ticked: 2 and 3 are reached while it
        // copies, not only 1 (the pdb) and 4 (the file done).
        assert(std::find(progress.ticks.begin(), progress.ticks.end(), size_t(2)) != progress.ticks.end()
               && "the bar moves inside the large file");
        assert(std::find(progress.ticks.begin(), progress.ticks.end(), size_t(3)) != progress.ticks.end()
               && "up to its last chunk");
        // The one item lands halfway through the items' half, not one step
        // short of a bar the copy filled.
        assert(std::find(progress.ticks.begin(), progress.ticks.end(), size_t(6)) != progress.ticks.end()
               && std::find(progress.ticks.begin(), progress.ticks.end(), size_t(5)) == progress.ticks.end()
               && "the item gets its share of the bar");
        // And the copy stored every byte of it, whole and readable.
        assert(result.backups.size() == 1);
        const fs::path archive =
            pathFromQString(result.backups[0].backupDir) / pathFromQString(result.backups[0].id) / "backup.zip";
        namespace sb = seabass::infrastructure::stick_backup;
        sb::PosixArchiveFile file(archive, sb::PosixArchiveFile::OpenMode::ReadOnly);
        const sb::Zip64Reader reader = sb::Zip64Reader::open(file);
        const auto index = reader.findEntry("PIONEER/rekordbox/big.db");
        assert(index.has_value());
        assert(reader.entries()[*index].size == 2 * chunkBytes + 1);
        const std::string stored = reader.readEntryToString(*index);
        assert(stored.size() == 2 * chunkBytes + 1);
        const auto chunk = static_cast<std::size_t>(chunkBytes);
        assert(stored.compare(0, chunk, std::string(chunk, 'x')) == 0
               && stored.compare(chunk, chunk, std::string(chunk, 'z')) == 0 && stored.back() == 'y');
        std::cout << "case 1c (the undo copy bar moves in chunks of a large file, #345) OK\n";
    }

    // 1d. #345: an undo copy that runs alongside the changes (playlist
    //     edits alone) is ticked by nothing while it copies, so it takes no
    //     stretch of its own: the items and the commit share the whole bar.
    //     Counted as its own stretch, the bar jumped to most of the way at
    //     the first item and sat there.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        const std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const fs::path big = pioneer / "rekordbox" / "big.db";
        {
            std::ofstream out(big, std::ios::binary | std::ios::trunc);
            const std::string bytes(static_cast<std::size_t>(
                                        2 * seabass::infrastructure::backup::FilesystemBackupStore::CopyChunkBytes + 1),
                                    'x');
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<BacksUpFiles>("a", std::vector<std::string>{pdb, pathToUtf8(big)}, "Edited"),
            std::make_shared<BacksUpFiles>("b", std::vector<std::string>{pdb}, "Edited"),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && result.appliedIds.size() == 2);
        assert(progress.starts.size() == 1 && progress.finishes == 1);
        const size_t total = progress.starts[0].second;
        assert(!progress.ticks.empty() && progress.ticks.back() == total && "the bar reaches its end");
        for (size_t i = 1; i < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] >= progress.ticks[i - 1] && "and only ever moves forward");
        }
        // Two items and the commit, a third of the bar each.
        assert(progress.ticks.front() == total / 3 && "the first item moves the bar a third, not most of it");
        std::cout << "case 1d (an undo copy alongside the changes leaves them the whole bar, #345) OK\n";
    }

    // 1e. #345: a file that shrinks after it was copied (a checkpoint of a
    //     WAL, say) does not hold the bar back: a label's stretch is what
    //     its copy told, not its files' sizes asked again. Two labels: the
    //     first copies big.db (three units), then export.pdb (one), and as
    //     export.pdb is read big.db shrinks to one unit. Counted again, the
    //     first label would be two units, not the four its copy told, and
    //     the second label's ticks would start from there: under the four
    //     already shown, so the bar (which never steps back) would stand
    //     still through second.db instead of moving with each chunk.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        constexpr std::uint64_t chunkBytes = seabass::infrastructure::backup::FilesystemBackupStore::CopyChunkBytes;
        const auto writeBig = [](const fs::path &file, std::uint64_t bytes) {
            std::ofstream out(file, std::ios::binary | std::ios::trunc);
            const std::string content(static_cast<std::size_t>(bytes), 'x');
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            assert(out.good());
        };
        const std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        const fs::path big = pioneer / "rekordbox" / "big.db";
        const fs::path second = pioneer / "rekordbox" / "second.db";
        writeBig(big, 2 * chunkBytes + 1);
        writeBig(second, 2 * chunkBytes + 1);
        const std::string bigPath = pathToUtf8(big);
        const std::string secondPath = pathToUtf8(second);
        // Written a moment ago, on FAT they would be read before the copy too.
        for (const std::string &file : {pdb, bigPath, secondPath}) {
            fs::last_write_time(pathFromUtf8(file), fs::file_time_type::clock::now() - std::chrono::minutes(1));
        }
        // Asked by the store as it reads each file into the archive, and by
        // nothing else here. When second.db is first read, the ticks so far
        // are the first label's.
        bool bigAsked = false;
        bool shrunk = false;
        size_t firstLabelTicks = 0;
        seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            if (path == bigPath) {
                bigAsked = true;
            }
            if (path == pdb && bigAsked && !shrunk) {
                shrunk = true;
                std::ofstream(big, std::ios::binary | std::ios::trunc) << "small";
            }
            if (path == secondPath && firstLabelTicks == 0) {
                firstLabelTicks = progress.ticks.size();
            }
            return std::nullopt;
        };
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<BacksUpFiles>("a", std::vector<std::string>{bigPath, pdb}, QString(), "first"),
            std::make_shared<BacksUpFiles>("b", std::vector<std::string>{secondPath}, QString(), "second"),
        };
        const auto result = runSaveLoop(changes, ctx);
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
        assert(result.error.isEmpty() && result.appliedIds == (QStringList{"a", "b"}) && "the save goes through");
        assert(result.backups.size() == 2 && "one record per label");
        assert(shrunk && "the precondition: big.db was copied before export.pdb, then shrank");
        // Four units for the first label, three for the second; the two
        // items and the commit get at least as much again, three units each.
        const size_t firstUnits = 3 + 1;
        const size_t copyUnits = firstUnits + 3;
        assert(progress.starts.size() == 1 && progress.starts[0].second == copyUnits + 3 * 3);
        assert(firstLabelTicks > 0 && progress.ticks[firstLabelTicks - 1] == firstUnits
               && "the first label told its four units");
        for (size_t i = 1; i < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] >= progress.ticks[i - 1] && "a shrunk file never steps the bar back");
        }
        // The second label's copy: every tick from its start to the end of
        // the copy's stretch. Each chunk of second.db moves the bar on from
        // the first label's four units: 5, 6, 7.
        std::vector<size_t> secondLabel;
        for (size_t i = firstLabelTicks; i < progress.ticks.size() && progress.ticks[i] <= copyUnits; ++i) {
            secondLabel.push_back(progress.ticks[i]);
        }
        assert(!secondLabel.empty());
        for (const size_t tick : secondLabel) {
            assert(tick > firstUnits && "the second label's ticks rise above the first label's told units");
        }
        for (const size_t reached : {firstUnits + 1, firstUnits + 2, firstUnits + 3}) {
            assert(std::find(secondLabel.begin(), secondLabel.end(), reached) != secondLabel.end()
                   && "each chunk of the second label moves the bar");
        }
        std::error_code ec;
        fs::remove(big, ec);
        fs::remove(second, ec);
        std::cout << "case 1e (a file that shrank after its copy does not hold the bar back, #345) OK\n";
    }

    // 1f. A large database in the undo copy, one file: the bar moves while
    //     it copies, the label names it and how many of its MB are done,
    //     and the archive is put on the stick as it goes, so the copy's
    //     stretch of the bar does not fill at memory speed and then stand
    //     still while the barrier waits for all of it at the stick's.
    {
        Log log;
        CancellationToken token;
        constexpr std::uint64_t mb = 1024 * 1024;
        constexpr std::uint64_t bigBytes = 12 * mb;
        const fs::path big = pioneer / "rekordbox" / "large.db";
        {
            // As a database of covers is: deflate cannot shrink it, so the
            // archive grows by the file's own size.
            std::ofstream out(big, std::ios::binary | std::ios::trunc);
            std::uint64_t state = 0x9E3779B97F4A7C15ull;
            std::string content(static_cast<std::size_t>(bigBytes), '\0');
            for (char &c : content) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                c = static_cast<char>(state);
            }
            out.write(content.data(), static_cast<std::streamsize>(content.size()));
            assert(out.good());
        }
        // How far the archive was on the stick at each tick of the bar.
        std::uint64_t settled = 0;
        // And a stick slow enough that the label's limit of ten a second
        // shows: each wait for it takes 150 ms.
        seabass::infrastructure::stick_backup::archiveSettledHookForTesting() = [&](std::uint64_t to) {
            settled = to;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        };
        std::vector<std::uint64_t> settledAtTick;
        struct SettleReporter : RecordingReporter
        {
            std::function<void()> onTick;
            void tick(size_t current) override
            {
                RecordingReporter::tick(current);
                onTick();
            }
        } settling;
        settling.onTick = [&] { settledAtTick.push_back(settled); };
        std::vector<std::chrono::steady_clock::time_point> saidAt;
        SaveContext ctx(token, settling, [&](const QString &s) {
            log.statuses << s;
            saidAt.push_back(std::chrono::steady_clock::now());
        }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<BacksUpFiles>("a", std::vector<std::string>{pathToUtf8(big)}),
        };
        const auto result = runSaveLoop(changes, ctx);
        seabass::infrastructure::stick_backup::archiveSettledHookForTesting() = nullptr;
        assert(result.error.isEmpty() && result.appliedIds == QStringList{"a"});
        // One unit per MB of the file; the bar ticks through them.
        const size_t copyUnits = bigBytes / mb;
        std::vector<size_t> copyTicks;
        for (const size_t tick : settling.ticks) {
            if (tick <= copyUnits) {
                copyTicks.push_back(tick);
            }
        }
        assert(copyTicks.size() >= copyUnits - 1 && "the bar moves with each MB of the one large file");
        // The label: the file by its name and its MB, from none to the
        // whole, moving between, and at most ten times a second but for
        // the first and the last.
        QStringList copying;
        std::vector<std::chrono::steady_clock::time_point> copyingAt;
        for (qsizetype i = 0; i < log.statuses.size(); ++i) {
            if (log.statuses[i].startsWith(QStringLiteral("Saving an undo copy: large.db ("))) {
                copying << log.statuses[i];
                copyingAt.push_back(saidAt[static_cast<size_t>(i)]);
            }
        }
        assert(copying.size() >= 3 && copying.front() == QStringLiteral("Saving an undo copy: large.db (0 of 12 MB)")
               && copying.back() == QStringLiteral("Saving an undo copy: large.db (12 of 12 MB)")
               && "the label names the large file and how far it is, and moves with it");
        for (size_t i = 2; i + 1 < copyingAt.size(); ++i) {
            assert(copyingAt[i] - copyingAt[i - 1] >= std::chrono::milliseconds(100)
                   && "at most ten labels a second");
        }
        for (const QString &status : copying) {
            assert(!status.contains(QStringLiteral("--")) && !status.contains(QChar(0x2014))
                   && !status.contains(QChar(0x2013)) && "calm words, no dashes");
        }
#if defined(__linux__)
        // Put on the stick as it goes: by the bar's last MB of the copy,
        // all but the last two stretches of it are on the stick, not none.
        assert(settledAtTick.size() == settling.ticks.size());
        size_t lastCopyTick = 0;
        for (size_t i = 0; i < settling.ticks.size(); ++i) {
            if (settling.ticks[i] <= copyUnits) {
                lastCopyTick = i;
            }
        }
        assert(settledAtTick[lastCopyTick] + 2 * seabass::infrastructure::backup::FilesystemBackupStore::SettleBytes
                       + mb
                   >= bigBytes
               && "the archive goes onto the stick while it is copied, not all at the barrier");
#endif
        // A stick that refuses the write while the copy is sent on to it:
        // the save stops before it writes anything, and says so.
        {
            Log refusedLog;
            RecordingReporter refusedProgress;
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = [] { return EIO; };
            SaveContext refusing(token, refusedProgress, [&](const QString &s) { refusedLog.statuses << s; }, rb, {});
            std::vector<std::shared_ptr<PendingChange>> again = {
                std::make_shared<BacksUpFiles>("b", std::vector<std::string>{pathToUtf8(big)}),
            };
            const auto refused = runSaveLoop(again, refusing);
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = nullptr;
            assert(refused.error.contains(QStringLiteral("could not back up before saving"))
                   && refused.error.contains(QStringLiteral("write failed")) && refused.appliedIds.isEmpty()
                   && refused.backups.empty() && "an error sending the copy on to the stick stops the save");
            assert(refused.error.count(QStringLiteral("could not back up before saving")) == 1
                   && "the reason is said once, not twice");
        }
        // The same refusal met by an undo copy that ran alongside, joined
        // by the save's own copy: its message already starts with the
        // words, and the save does not say them a second time.
        {
            Log joinedLog;
            RecordingReporter joinedProgress;
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = [] { return EIO; };
            SaveContext joining(token, joinedProgress, [&](const QString &s) { joinedLog.statuses << s; }, rb, {});
            const bool started = joining.startUndoCopyInBackground({{pathToUtf8(big), "test"}});
            std::vector<std::shared_ptr<PendingChange>> again = {
                std::make_shared<BacksUpFiles>("b", std::vector<std::string>{pathToUtf8(big)}),
            };
            const auto joined = runSaveLoop(again, joining);
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = nullptr;
            assert(started && "the copy alongside was started");
            assert(joined.error.contains(QStringLiteral("could not back up before saving"))
                   && joined.appliedIds.isEmpty() && "the copy alongside that failed stops the save");
            assert(joined.error.count(QStringLiteral("could not back up before saving")) == 1
                   && "the reason is said once, not twice, when it comes from the copy alongside");
        }
        // A full stick says so, in words that tell what to do, whichever
        // write of the undo copy met it: the archive, or the record's
        // identity. Nothing is written yet, so it says nothing was changed.
        // (#416)
        {
            const auto saysStickFull = [](const QString &error) {
                return error.contains(QStringLiteral("the stick is full"))
                       && error.contains(QStringLiteral("Nothing was changed"))
                       && error.contains(QStringLiteral("take the stick out"))
                       && !error.contains(QStringLiteral("could not write the identity"))
                       && !error.contains(QStringLiteral("could not back up"));
            };
            const auto saveOnce = [&] {
                Log fullLog;
                RecordingReporter fullProgress;
                SaveContext full(token, fullProgress, [&](const QString &s) { fullLog.statuses << s; }, rb, {});
                std::vector<std::shared_ptr<PendingChange>> again = {
                    std::make_shared<BacksUpFiles>("b", std::vector<std::string>{pathToUtf8(big)}),
                };
                return runSaveLoop(again, full);
            };
#if !defined(_WIN32)
            // The settle hook sets errno, which the Windows archive does not read.
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = [] { return ENOSPC; };
            const auto archiveFull = saveOnce();
            seabass::infrastructure::stick_backup::archiveSettleFailsForTesting() = nullptr;
            assert(saysStickFull(archiveFull.error) && archiveFull.appliedIds.isEmpty() && archiveFull.backups.empty()
                   && "a full stick met by the archive says the stick is full");
#endif

            int identityRefused = 0;
            seabass::infrastructure::setDurableStepFailureForTests(
                [&identityRefused](const std::string &path, seabass::infrastructure::DurableStep step) {
                    // Written as a temporary file next to it, then renamed.
                    const bool identity = pathToUtf8(seabass::pathFromUtf8(path).filename()).rfind(".identity", 0) == 0;
                    if (identity && step == seabass::infrastructure::DurableStep::Write) {
                        ++identityRefused;
                        return ENOSPC;
                    }
                    return 0;
                });
            const auto identityFull = saveOnce();
            seabass::infrastructure::setDurableStepFailureForTests(nullptr);
            assert(identityRefused > 0 && "the record's identity write was the one refused");
            assert(saysStickFull(identityFull.error) && identityFull.appliedIds.isEmpty()
                   && identityFull.backups.empty() && "a full stick met by the record says the stick is full");
        }
        std::error_code ec;
        fs::remove(big, ec);
        std::cout << "case 1f (one large file: the bar, the label and the stick move together) OK\n";
    }

    // 1g. Each file is looked at as it is copied, not all of them first:
    //     the up-front look at every file the undo copy holds was a pass
    //     over thousands of analysis files with the bar standing still
    //     before it first moved. The last of three files is first looked
    //     at after the bar moved for the first.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        std::vector<std::string> files;
        for (const char *name : {"one.dat", "two.dat", "three.dat"}) {
            const fs::path file = pioneer / "rekordbox" / name;
            std::ofstream(file, std::ios::binary | std::ios::trunc) << "analysis " << name;
            // Written a while ago, as a stick's analysis files are: a file
            // written in the last two seconds has its head read up front.
            fs::last_write_time(file, fs::last_write_time(file) - std::chrono::seconds(10));
            files.push_back(pathToUtf8(file));
        }
        // Asked when a file's head is read for its note and when it is
        // copied; counted only until the change begins, which notes the
        // files again for its own rollback.
        std::optional<size_t> ticksWhenLastLooked;
        std::map<std::string, int> looks;
        seabass::infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            if (path == files.back() && !ticksWhenLastLooked) {
                ticksWhenLastLooked = progress.ticks.size();
            }
            if (!log.statuses.contains(QStringLiteral("apply a"))) {
                ++looks[path];
            }
            return false;
        };
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<BacksUpFiles>("a", files)};
        const auto result = runSaveLoop(changes, ctx);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        assert(result.error.isEmpty() && result.appliedIds == QStringList{"a"});
        assert(ticksWhenLastLooked.has_value() && "the precondition: the last file was looked at");
        assert(*ticksWhenLastLooked > 0 && "the bar moved before the last file was first looked at");
        for (const std::string &file : files) {
            assert(looks[file] >= 2 && "each file's head is noted before its copy, and then it is copied");
        }
        assert(log.statuses.contains(QStringLiteral("Saving an undo copy: 1 of 3 files"))
               && "small files are counted in the label");
        for (const std::string &file : files) {
            std::error_code ec;
            fs::remove(pathFromUtf8(file), ec);
        }
        std::cout << "case 1g (each file is looked at as it is copied) OK\n";
    }

    // 1h. Every file is noted before the first copy (so a change another
    //     program makes to one not copied yet stops the save, see
    //     open_file_replace_test), and the bar moves through that too: one
    //     unit per UndoCopyFilesCheckedPerUnit files, under its own label,
    //     before the copy's.
    {
        Log log;
        CancellationToken token;
        RecordingReporter progress;
        constexpr size_t count = 3 * SaveContext::UndoCopyFilesCheckedPerUnit + 8;
        std::vector<std::string> files;
        const fs::path folder = pioneer / "rekordbox" / "many";
        fs::create_directories(folder);
        for (size_t i = 0; i < count; ++i) {
            const fs::path file = folder / ("file" + std::to_string(i) + ".dat");
            std::ofstream(file, std::ios::binary | std::ios::trunc) << "analysis " << i;
            files.push_back(pathToUtf8(file));
        }
        SaveContext ctx(token, progress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<BacksUpFiles>("a", files)};
        const auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && result.appliedIds == QStringList{"a"});
        const size_t checkUnits = 3;
        assert(progress.starts.size() == 1 && progress.ticks.size() > checkUnits);
        for (size_t i = 0; i < checkUnits; ++i) {
            assert(progress.ticks[i] == i + 1 && "the bar moves while the files are noted");
        }
        for (size_t i = 1; i < progress.ticks.size(); ++i) {
            assert(progress.ticks[i] >= progress.ticks[i - 1] && "and only forward");
        }
        assert(progress.ticks.back() == progress.starts[0].second && "to its end");
        const qsizetype checked = log.statuses.indexOf(QStringLiteral("Saving an undo copy: checking %1 of %1 files").arg(count));
        const qsizetype copying = log.statuses.indexOf(QStringLiteral("Saving an undo copy: 1 of %1 files").arg(count));
        assert(checked >= 0 && copying > checked && "the label says the files are checked, then copied");
        std::error_code ec;
        fs::remove_all(folder, ec);
        std::cout << "case 1h (every file noted first, with the bar moving) OK\n";
    }

    // 2. Cancel lands between changes: the change that was running when
    //    the request came in completes, nothing after it starts.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        bool hookOk = true;
        ctx.onFinish([&](bool ok) { hookOk = ok; });
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log),
            std::make_shared<FakeChange>("b", Behavior::CancelDuringApply, log),
            std::make_shared<FakeChange>("c", Behavior::Ok, log),
            std::make_shared<FakeChange>("d", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds == (QStringList{"a", "b"}));
        assert(result.cancelled && result.error.isEmpty());
        assert(log.applied == (QStringList{"a", "b"}));
        assert(!hookOk);
        std::cout << "case 2 (cancel stops between changes) OK\n";
    }

    // 3. A failing change stops the loop, and the save goes back whole:
    //    every change stays pending, the ones before it included. A
    //    throwing one is reported the same way, with its message.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log),
            std::make_shared<FakeChange>("b", Behavior::Fail, log),
            std::make_shared<FakeChange>("c", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(log.applied == (QStringList{"a"}) && "a did run before b failed");
        assert(result.failedId == "b" && result.error == "nope" && !result.cancelled);

        SaveContext ctx2(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> throwing = {
            std::make_shared<FakeChange>("x", Behavior::Throw, log),
        };
        auto r2 = runSaveLoop(throwing, ctx2);
        assert(r2.appliedIds.isEmpty() && r2.failedId == "x" && r2.error == "boom");
        std::cout << "case 3 (failure stops the loop) OK\n";
    }

    // 2b. A cancel that arrives inside a unit -- one track written in a
    //     piece per catalog -- lets the rest of that unit land, then stops
    //     before the next. A track restored in rekordbox and not in Engine
    //     is the half-written state a cancel must never leave.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("t1:rekordbox", QStringList{"t1"}, Behavior::CancelDuringApply, log),
            std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t2:rekordbox", QStringList{"t2"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t2:engine", QStringList{"t2"}, Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.cancelled && !result.rolledBack);
        assert(result.appliedIds == (QStringList{"t1:rekordbox", "t1:engine"}) && "t1 lands whole, t2 not at all");
        assert(log.applied == (QStringList{"t1:rekordbox", "t1:engine"}));
        std::cout << "case 2b (a cancel inside a unit lets the unit finish) OK\n";
    }

    // 2c. The pieces of a unit staged apart, and linked through a change
    //     that holds more than one: Sync after Rekordbox Export adds t1 and
    //     t3 to Engine, puts both into playlist p, and writes t1's cues
    //     last. A cancel while t1 is added lets t3's add, the membership
    //     and t1's cues land -- t3 because the membership holds it -- and
    //     not t9's cues, which share nothing with them.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("add-t1", QStringList{"t1"}, Behavior::CancelDuringApply, log),
            std::make_shared<UnitPiece>("add-t3", QStringList{"t3"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("cues-t9", QStringList{"t9"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("members-p", QStringList{"p", "t1", "t3"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("cues-t1", QStringList{"t1"}, Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.cancelled && !result.rolledBack);
        assert(result.appliedIds == (QStringList{"add-t1", "add-t3", "members-p", "cues-t1"})
               && "every piece linked to t1 lands, in staging order, and t9's cues do not");
        assert(log.applied == result.appliedIds);
        std::cout << "case 2c (a cancel finishes a unit staged apart, and what it is linked through) OK\n";
    }

    // 2d. A change a cancel let land fails: the save goes back whole and
    //     reads as the failure it is, not as a cancel. Nothing the cancel
    //     would have kept was kept, and the pages decide on `cancelled`.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("add-t1", QStringList{"t1"}, Behavior::CancelDuringApply, log),
            std::make_shared<UnitPiece>("members-p", QStringList{"p", "t1"}, Behavior::Fail, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(!result.cancelled && "a failed save is not reported as cancelled");
        assert(!result.error.isEmpty() && result.rolledBack && result.appliedIds.isEmpty());
        std::cout << "case 2d (a linked change that fails after a cancel fails the save, not cancels it) OK\n";
    }

    // 2e. A change left alone wrote nothing, so its unit has not begun: a
    //     later piece of it that meets a damaged Engine row is skipped with
    //     the rest of the unit, and the save goes on.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("t1:rekordbox", QStringList{"t1"}, Behavior::LeaveAlone, log),
            std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::DamagedRow, log),
            std::make_shared<UnitPiece>("t1:onelibrary", QStringList{"t1"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t2:engine", QStringList{"t2"}, Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        if (!result.error.isEmpty()) {
            std::cerr << "case 2e: the save failed: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && !result.rolledBack && "a unit left alone so far does not fail the save");
        assert(log.applied == (QStringList{"t2:engine"}) && "the rest of the save lands");
        assert(result.damagedRowIds == (QStringList{"t1:engine", "t1:onelibrary"}));
        assert(result.leftAloneIds == (QStringList{"t1:rekordbox", "t1:engine", "t1:onelibrary"}));
        assert(std::any_of(result.notes.begin(), result.notes.end(),
                           [](const QString &note) { return note.contains("row 7: quickCues is damaged"); })
               && "the damaged row is named");
        std::cout << "case 2e (a damaged row after a piece left alone skips the unit) OK\n";
    }

    // 2f. The opposite: a unit that did write something cannot be taken back
    //     alone, whether another piece of it was left alone or not, and an
    //     ordinary skip may have written part. The save goes back whole.
    {
        const std::vector<std::vector<Behavior>> before = {
            {Behavior::Ok},
            {Behavior::Ok, Behavior::LeaveAlone},
            {Behavior::LeaveAlone, Behavior::Ok},
            {Behavior::Skip},
        };
        for (std::size_t n = 0; n < before.size(); ++n) {
            Log log;
            CancellationToken token;
            SaveContext ctx(token, noProgress, {}, rb, {});
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (const Behavior behavior : before[n]) {
                changes.push_back(std::make_shared<UnitPiece>(QString("t1:%1").arg(changes.size()), QStringList{"t1"},
                                                              behavior, log));
            }
            changes.push_back(
                std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::DamagedRow, log));
            changes.push_back(std::make_shared<UnitPiece>("t2:engine", QStringList{"t2"}, Behavior::Ok, log));
            auto result = runSaveLoop(changes, ctx);
            if (!result.rolledBack) {
                std::cerr << "case 2f: the save with pieces " << n << " went on\n";
            }
            assert(result.rolledBack && result.failedId == "t1:engine" && result.appliedIds.isEmpty());
            assert(result.error.contains("Other parts of the same change had been written already"));
            assert(!log.applied.contains("t2:engine"));
        }
        std::cout << "case 2f (a damaged row after a piece that was written fails the save) OK\n";
    }

    // 2g. A cancel that arrives when all of a unit so far was left alone
    //     stops there: nothing of the unit is on the stick to finish.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("t1:rekordbox", QStringList{"t1"}, Behavior::LeaveAloneAndCancel, log),
            std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t2:engine", QStringList{"t2"}, Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.cancelled && !result.rolledBack && result.error.isEmpty());
        assert(log.applied.isEmpty() && "a unit nothing was written of is not finished");
        assert(result.appliedIds == (QStringList{"t1:rekordbox"}));
        std::cout << "case 2g (a cancel does not finish a unit left alone so far) OK\n";
    }

    // 2h. A piece left alone does not stop its unit: the pieces after it
    //     are applied, as each looks at its own library.
    {
        Log log;
        bool begunAfterLeftAlone = true;
        bool begunAfterWritten = false;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("t1:rekordbox", QStringList{"t1"}, Behavior::LeaveAlone, log),
            std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::Ok, log,
                                        [&](SaveContext &c) { begunAfterLeftAlone = c.unitBegun(); }),
            std::make_shared<UnitPiece>("t1:onelibrary", QStringList{"t1"}, Behavior::Ok, log,
                                        [&](SaveContext &c) { begunAfterWritten = c.unitBegun(); }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && log.applied == (QStringList{"t1:engine", "t1:onelibrary"}));
        assert(!begunAfterLeftAlone && "a piece left alone does not begin its unit");
        assert(begunAfterWritten && "one that was written does");
        std::cout << "case 2h (the unit goes on after a piece left alone, and begins with the first written) OK\n";
    }

    // 2i. A cancel that arrives while a piece meets a damaged Engine row:
    //     the other pieces of its unit leave the staged list with it. Kept
    //     staged, the next save would write them without it. Nothing else
    //     is written, also not what is only linked to the unit through
    //     another change.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<UnitPiece>("t1:engine", QStringList{"t1"}, Behavior::DamagedRowAndCancel, log),
            std::make_shared<UnitPiece>("t1:rekordbox", QStringList{"t1"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t2:engine", QStringList{"t2"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t3:add", QStringList{"t3"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("playlist", QStringList{"t1", "t3"}, Behavior::Ok, log),
            std::make_shared<UnitPiece>("t1:onelibrary", QStringList{"t1"}, Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        const QStringList unit{"t1:engine", "t1:rekordbox", "playlist", "t1:onelibrary"};
        if (result.appliedIds != unit) {
            std::cerr << "case 2i: off the staged list: " << result.appliedIds.join(' ').toStdString() << "\n";
        }
        assert(result.cancelled && !result.rolledBack && result.error.isEmpty());
        assert(result.appliedIds == unit && "the whole unit leaves the staged list, and nothing else");
        assert(result.leftAloneIds == unit && result.damagedRowIds == unit);
        assert(log.applied.isEmpty() && "nothing is written after the cancel");
        std::cout << "case 2i (a cancel at a damaged row does not split the unit) OK\n";
    }

    // 4b. A cancel while the changes read the stick again (#424) stops the
    //     reading there: the changes after it do not read the stick, and
    //     nothing is applied.
    {
        Log log;
        int checks = 0;
        CancellationToken token;
        SaveContext ctx(token, noProgress, [&](const QString &s) { log.statuses << s; }, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ChecksBeforeSave>("a", true, checks, log),
            std::make_shared<ChecksBeforeSave>("b", false, checks, log),
            std::make_shared<ChecksBeforeSave>("c", false, checks, log),
        };
        auto result = runSaveLoop(changes, ctx);
        if (checks != 1) {
            std::cerr << "case 4b: " << checks << " changes read the stick again after the cancel came\n";
        }
        assert(checks == 1 && "no change reads the stick after a cancel");
        assert(log.statuses.contains("Checking what changed on the stick since you chose this")
               && "the look at the stick before writing is named on the label (#424)");
        assert(result.cancelled && result.appliedIds.isEmpty() && log.applied.isEmpty());
        std::cout << "case 4b (a cancel while the stick is read again stops the reading) OK\n";
    }

    // 4. An already-cancelled token applies nothing at all.
    {
        Log log;
        CancellationToken token;
        token.cancel();
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.cancelled && log.applied.isEmpty());
        std::cout << "case 4 (pre-cancelled) OK\n";
    }

    // 5. backupOnce() backs a file up once per save however many changes
    //    ask, and the backup is what the loop hands back for undo.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
        int madeNow = 0;
        auto backup = [&](SaveContext &c) { madeNow += c.backupOnce(pdb, "test") ? 1 : 0; };
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log, backup),
            std::make_shared<FakeChange>("b", Behavior::Ok, log, backup),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(madeNow == 1);
        assert(result.backups.size() == 1);
        assert(fs::is_directory(pathFromQString(result.backups[0].backupDir)));
        assert(result.backups[0].backupDir == pathToQString(root / "Seabass" / "backups"));
        assert(fs::exists(root / "Seabass" / "seabass.log"));
        std::cout << "case 5 (backupOnce dedups and feeds undo) OK\n";
    }

    // 5b. A change needs a second record and the stick does not take the
    //     note of it: nothing of that change is written, what the change
    //     before it wrote goes back, and the message says what to do. The
    //     same for the undo copy made before the first change (#589).
    {
        Log log;
        CancellationToken token;
        const fs::path earlier = pioneer / "rekordbox" / "earlier.dat";
        const fs::path later = pioneer / "rekordbox" / "later.dat";
        std::ofstream(earlier, std::ios::binary | std::ios::trunc) << "earlier";
        std::ofstream(later, std::ios::binary | std::ios::trunc) << "later";
        const fs::path note = seabass::infrastructure::backup::interruptedSaveNote(
            pathToUtf8(root / "Seabass" / "backups"));
        fs::remove(note);  // the loop alone leaves the one of the save above
        bool refuse = false;
        seabass::infrastructure::setDurableStepFailureForTests(
            [&refuse](const std::string &path, seabass::infrastructure::DurableStep) {
                return refuse && path.find(".save-in-progress") != std::string::npos ? EIO : 0;
            });
        const auto write = [](const fs::path &file) {
            assert(seabass::infrastructure::writeFileDurablyAtomic(pathToUtf8(file), "written"));
        };
        const auto bytes = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto saysWhatToDo = [](const QString &error) {
            return error.contains(QStringLiteral("could not be written to the stick"))
                && error.contains(QStringLiteral("The save did not go on"))
                && error.contains(QStringLiteral("then save again")) && !error.contains(QStringLiteral("--"));
        };
        bool laterWritten = false;
        SaveContext ctx(token, noProgress, {}, rb, {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log, [&](SaveContext &c) {
                c.backupOnce(pathToUtf8(earlier), "earlier");
                write(earlier);
            }),
            std::make_shared<FakeChange>("b", Behavior::Ok, log, [&](SaveContext &c) {
                assert(bytes(earlier) == "written");
                refuse = true;
                c.backupOnce(pathToUtf8(later), "later");
                laterWritten = true;
                write(later);
            }),
        };
        const auto result = runSaveLoop(changes, ctx);
        std::cout << "  says: " << result.error.toStdString() << "\n";
        assert(!laterWritten && result.failedId == "b" && result.appliedIds.isEmpty() && result.rolledBack);
        assert(saysWhatToDo(result.error));
        assert(bytes(earlier) == "earlier" && bytes(later) == "later");
        assert(result.backups.empty() && !fs::exists(note));

        SaveContext before(token, noProgress, {}, rb, {});
        const auto refused =
            runSaveLoop({std::make_shared<BacksUpFiles>("c", std::vector<std::string>{pathToUtf8(later)})}, before);
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        std::cout << "  says: " << refused.error.toStdString() << "\n";
        assert(saysWhatToDo(refused.error) && refused.appliedIds.isEmpty() && refused.backups.empty());
        std::error_code ec;
        fs::remove(earlier, ec);
        fs::remove(later, ec);
        std::cout << "case 5b (no note for a second record: the save goes back) OK\n";
    }

    // 6. shared<T>() creates a per-save resource once and hands the same
    //    one to every change.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        int created = 0;
        int uses = 0;  // read in the save: it closes what it shares as it ends
        Counter *seen = nullptr;
        auto use = [&](SaveContext &c) {
            Counter &counter = c.shared<Counter>("counter", [&]() {
                created++;
                return std::make_unique<Counter>();
            });
            uses = ++counter.uses;
            assert(seen == nullptr || seen == &counter);
            seen = &counter;
        };
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log, use),
            std::make_shared<FakeChange>("b", Behavior::Ok, log, use),
            std::make_shared<FakeChange>("c", Behavior::Ok, log, use),
        };
        runSaveLoop(changes, ctx);
        assert(created == 1 && seen && uses == 3);
        std::cout << "case 6 (shared resources) OK\n";
    }

    // 7. A finish hook that throws (a scratch commit that failed) turns the
    //    whole save into "nothing landed": every change stays pending so a
    //    retry re-applies it, and the later hooks still run.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        bool laterRan = false;
        ctx.onFinish([](bool) { throw std::runtime_error("commit failed"); });
        ctx.onFinish([&](bool) { laterRan = true; });
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log),
            std::make_shared<FakeChange>("b", Behavior::Ok, log),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(result.error == "commit failed");
        assert(laterRan);
        std::cout << "case 7 (finish hook failure) OK\n";
    }

    // 8. The system is kept awake for the whole save, and let go after it --
    //    failed or not. A suspend halfway through leaves a stick half-written.
    {
        struct Counts
        {
            int acquires = 0;
            int releases = 0;
            bool held = false;
        };
        class FakeSleep : public SleepInhibitor::Backend
        {
        public:
            explicit FakeSleep(std::shared_ptr<Counts> counts) : m_counts(std::move(counts)) {}
            bool acquire(const QString &) override
            {
                ++m_counts->acquires;
                m_counts->held = true;
                return true;
            }
            void release() override
            {
                ++m_counts->releases;
                m_counts->held = false;
            }

        private:
            std::shared_ptr<Counts> m_counts;
        };
        auto counts = std::make_shared<Counts>();
        SleepInhibitor::setBackendForTesting(std::make_unique<FakeSleep>(counts));

        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        bool heldDuringApply = false;
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log, [&](SaveContext &) { heldDuringApply = counts->held; }),
            std::make_shared<FakeChange>("b", Behavior::Fail, log),
        };
        runSaveLoop(changes, ctx);
        assert(heldDuringApply && "the system must be kept awake while a change is applied");
        assert(counts->acquires == 1 && counts->releases == 1);
        assert(!counts->held && "and let go once the save is over");
        assert(SleepInhibitor::activeHolds() == 0);
        SleepInhibitor::setBackendForTesting(nullptr);
        std::cout << "case 8 (kept awake for the save, let go after) OK\n";
    }

    // ---- #42: Seabass's own pdb write does not re-arm the import prompt ----
    //
    // Level before, moved by the save: Engine follows, in the same save,
    // and the follow-up is backed up with it so Undo Last Save puts both
    // numbers back together. Through a scratch copy (the rekordbox writes
    // are not on the stick until the finish hooks commit them, so the new
    // sequence has to be read from where they are) and straight to the
    // stick.
    for (const int hint : {100000, 1}) {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-level", 500, 500);
        bool usedScratch = false;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(stick.pioneer, 501, hint, &usedScratch)}, ctx);
        assert(result.error.isEmpty() && result.warning.isEmpty());
        assert(usedScratch == (hint > 1) && "both write paths are exercised");
        assert(pdbSequence(stick.pioneer) == 501);
        assert(engineCounter(stick.engine) == 501 && "the player stays quiet: Seabass's edit is not a new export");
        assert(result.appliedIds == QStringList{QStringLiteral("cleanup:moves")}
               && "the follow-up is the save's own step, not a change the page staged");
        bool engineBackedUp = false;
        // Its label after the timestamp, maybe with a "-1": the second
        // run makes its record in the same second as the first, and a name
        // is never made twice.
        static const QRegularExpression importCounter(QStringLiteral("^\\d{8}T\\d{6}-engine-import-counter(-\\d+)?$"));
        for (const UndoableBackup &backup : result.backups) {
            engineBackedUp = engineBackedUp || importCounter.match(backup.id).hasMatch();
        }
        assert(engineBackedUp && "and it is backed up with the save, so Undo Last Save puts it back too");
    }
    std::cout << "case 9 (a save that moves the pdb sequence carries it into Engine, scratch and direct) OK\n";

    // 9b. A save that declares export.pdb backs m.db up with it, before any
    //     change runs, under the save's first label: one undo record, not
    //     a second one opened by the import step after the changes. Undo
    //     Last Save puts m.db back the bytes it was.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-upfront", 500, 500);
        const fs::path mdb = stick.engine / "Database2" / "m.db";
        const auto bytesOf = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const std::string mdbBefore = bytesOf(mdb);
        const std::string pdbBefore = bytesOf(stick.pioneer / "rekordbox" / "export.pdb");
        const QString rbPath = pathToQString(stick.pioneer);
        const QString enginePath = pathToQString(stick.engine);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, rbPath, enginePath);
        auto result = runSaveLoop(
            {std::make_shared<BacksUpFiles>("declares-pdb", std::vector<std::string>{pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb")}),
             std::make_shared<MovesPdbSequence>(stick.pioneer, 501, 1)},
            ctx);
        assert(result.error.isEmpty() && result.warning.isEmpty());
        assert(engineCounter(stick.engine) == 501);
        assert(result.backups.size() == 1 && "m.db joins the save's one record");
        // Its label after the timestamp, maybe with a "-1" (a name is never
        // made twice): not the import step's.
        static const QRegularExpression importStep(QStringLiteral("^\\d{8}T\\d{6}-engine-import-counter(-\\d+)?$"));
        assert(!importStep.match(result.backups.front().id).hasMatch()
               && "the import step found m.db already backed up");
        assert(bytesOf(mdb) != mdbBefore);

        CancellationToken undoToken;
        SaveContext undoCtx(undoToken, noProgress, nullptr, rbPath, enginePath);
        auto undone = runSaveLoop({std::make_shared<RestoreBackupsChange>(result.backups)}, undoCtx);
        assert(undone.error.isEmpty());
        assert(bytesOf(mdb) == mdbBefore && "Undo Last Save puts m.db back the bytes it was");
        assert(bytesOf(stick.pioneer / "rekordbox" / "export.pdb") == pdbBefore);
        assert(engineCounter(stick.engine) == 500);
        std::cout << "case 9b (m.db is backed up up front with a save that declares export.pdb, and Undo restores it) OK\n";
    }

    // Apart before: the stick already had an import offer pending. It used
    // to be left pending, on the thought that the rekordbox library had
    // really moved on. Sebastian, 2026-10-02: that prompt is the data loss
    // Seabass exists to prevent, so a save levels the two whatever they
    // were. See keepImportLevel().
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-apart", 500, 400);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(stick.pioneer, 501, 1)}, ctx);
        assert(result.error.isEmpty());
        assert(engineCounter(stick.engine) == 501 && "a pending offer is settled by the save");
        std::cout << "case 10 (an import offer that was already pending is settled by the save) OK\n";
    }

    // Level, and the save does not move the sequence: Engine is not
    // written, not even backed up.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-still", 500, 500);
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<FakeChange>("addcue:a", Behavior::Ok, log)}, ctx);
        assert(result.error.isEmpty() && result.backups.empty());
        assert(engineCounter(stick.engine) == 500);
        std::cout << "case 11 (a save that leaves the pdb alone leaves Engine alone) OK\n";
    }

    // 11b. The same save on a WAL-mode m.db. The import level is checked
    //      twice, before the finish hooks (keepImportLevel, here without an
    //      Engine session, so on the stick) and after them
    //      (settleImportLevel). Neither may open the live m.db: even a
    //      read-only open of a WAL-mode database leaves -shm and -wal
    //      beside it, on a stick whose Engine side this save did not
    //      write. Nothing new may appear in Database2.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-still-wal", 500, 500);
        const fs::path mdb = stick.engine / "Database2" / "m.db";
        {
            // SQLCipher without a key opens a plain SQLite file.
            seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
            seabass::infrastructure::onelibrary::SqlCipherDb db(lib, pathToUtf8(mdb), /*readOnly=*/false);
            db.exec("PRAGMA journal_mode=WAL;");
        }
        const auto namesIn = [](const fs::path &dir) {
            std::vector<std::string> names;
            for (const auto &entry : fs::directory_iterator(dir)) {
                names.push_back(pathToUtf8(entry.path().filename()));
            }
            std::sort(names.begin(), names.end());
            return names;
        };
        const std::vector<std::string> before = namesIn(mdb.parent_path());
        assert(before == std::vector<std::string>{"m.db"} && "the last connection's close took -wal and -shm away");
        std::ifstream header(mdb, std::ios::binary);
        char bytes[20] = {};
        header.read(bytes, sizeof bytes);
        assert(bytes[18] == 2 && "m.db is in WAL mode");
        const auto bytesOf = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        const std::string mdbBefore = bytesOf(mdb);
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer), pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<FakeChange>("addcue:a", Behavior::Ok, log)}, ctx);
        assert(result.error.isEmpty() && result.warning.isEmpty() && result.backups.empty());
        const std::vector<std::string> after = namesIn(mdb.parent_path());
        for (const std::string &name : after) {
            if (std::find(before.begin(), before.end(), name) == before.end()) {
                std::cerr << "new beside m.db: " << name << "\n";
            }
        }
        assert(after == before && "checking the import level leaves nothing beside a WAL-mode m.db");
        assert(bytesOf(mdb) == mdbBefore);
        assert(engineCounter(stick.engine) == 500);
        std::cout << "case 11b (checking the import level leaves a WAL-mode m.db alone) OK\n";
    }

    // Engine's own libraries number the Information row 1, a library
    // libdjinterop created numbers it 2. Neither is assumed.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-row2", 500, 500, /*rowId=*/2);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(stick.pioneer, 502, 1)}, ctx);
        assert(result.error.isEmpty() && engineCounter(stick.engine) == 502);
        std::cout << "case 12 (the Information row's id is not assumed) OK\n";
    }

    // No Engine library on the stick: nothing is created, nothing written.
    {
        TwoCatalogs stick = makeTwoCatalogStick(root / "import-noengine", 500, 500);
        fs::remove_all(stick.engine);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(stick.pioneer, 501, 1)}, ctx);
        assert(result.error.isEmpty() && result.warning.isEmpty());
        assert(!fs::exists(stick.engine) && "no Engine library is conjured up");
        std::cout << "case 13 (no Engine library, no Engine write) OK\n";
    }

    // Cancelled after the pdb moved: what landed is committed, so the
    // counter still follows it.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-cancel", 500, 500);
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(stick.pioneer, 501, 100000),
                                   std::make_shared<FakeChange>("stop", Behavior::CancelDuringApply, log),
                                   std::make_shared<FakeChange>("never", Behavior::Ok, log)},
                                  ctx);
        assert(result.cancelled);
        assert(pdbSequence(stick.pioneer) == 501 && engineCounter(stick.engine) == 501);
        std::cout << "case 14 (a cancelled save still carries the sequence it moved) OK\n";
    }

    // The rekordbox scratch copy does not make it back onto the stick.
    // The counter was written before the finish hooks ran; left there, it
    // would be ahead of the pdb that is really on the stick, and Seabass
    // itself would have armed the prompt. It is put back to match.
#if !defined(_WIN32)
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-commit-fails", 500, 500);
        const fs::path rekordboxDir = stick.pioneer / "rekordbox";
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        bool usedScratch = false;
        auto result = runSaveLoop({std::make_shared<MovesPdbSequence>(
                                      stick.pioneer, 501, 100000, &usedScratch,
                                      [&] { fs::permissions(rekordboxDir, fs::perms::owner_read | fs::perms::owner_exec); })},
                                  ctx);
        fs::permissions(rekordboxDir, fs::perms::owner_all);
        assert(usedScratch && "the pdb went through a scratch copy, whose commit is what fails here");
        assert(!result.error.isEmpty() && "the failed commit is reported");
        assert(pdbSequence(stick.pioneer) == 500 && "the new pdb never reached the stick");
        assert(engineCounter(stick.engine) == 500 && "and Engine is not left ahead of it");
        std::cout << "case 15 (a pdb commit that fails does not leave Engine ahead of it) OK\n";
    }
#endif

    // "Mark as imported" staged together with a repair that rewrites the
    // pdb: the mark carries the sequence from when it was staged, the
    // repair moves past it. The two were apart before the save, but the
    // user asked in this very save for them to be level.
    {
        const TwoCatalogs stick = makeTwoCatalogStick(root / "import-mark-and-move", 500, 400);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        auto result = runSaveLoop(
            {std::make_shared<MarkRekordboxImportedChange>(pathToQString(stick.engine), 500),
             std::make_shared<MovesPdbSequence>(stick.pioneer, 501, 1)},
            ctx);
        assert(result.error.isEmpty());
        assert(engineCounter(stick.engine) == 501 && "marked imported means imported as the save left it");
        std::cout << "case 16 (a mark staged with a pdb rewrite ends level) OK\n";
    }

    // 17. A skip settles the change without counting it as done. It leaves
    //     the pending list with the applied ones (appliedIds: nothing of it
    //     is left to retry) and is named again in skippedIds, which the
    //     summary subtracts -- before, a skip was a success, and a save in
    //     which every image had become unreadable since the scan reported
    //     every track repaired. A finish-hook failure takes skippedIds down
    //     with appliedIds: "report every change as still pending".
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, rb, {});
        auto result = runSaveLoop({std::make_shared<FakeChange>("a", Behavior::Ok, log),
                                   std::make_shared<FakeChange>("b", Behavior::Skip, log),
                                   std::make_shared<FakeChange>("c", Behavior::Ok, log)},
                                  ctx);
        assert(result.error.isEmpty());
        assert(result.appliedIds == (QStringList{"a", "b", "c"}));
        assert(result.skippedIds == QStringList{"b"});

        SaveContext failing(token, noProgress, nullptr, rb, {});
        failing.onFinish([](bool) { throw std::runtime_error("commit failed"); });
        auto lost = runSaveLoop({std::make_shared<FakeChange>("s", Behavior::Skip, log)}, failing);
        assert(lost.appliedIds.isEmpty() && lost.skippedIds.isEmpty());
        std::cout << "case 17 (a skip is settled, and counted apart) OK\n";
    }

    // 18. The real artwork change: one track repaired, one deleted since
    //     the scan, one whose image stopped reading. Only the first is a
    //     repair. Before, all three came back success() and the summary
    //     said "3 tracks repaired".
    {
        const fs::path stickRoot = root / "artwork-skip";
        const fs::path library = stickRoot / "Engine Library";
        fs::create_directories(library / "Database2");
        fs::create_directories(library / "Artwork");
        seabass::testing::createEngineArtworkTables(library / "Database2" / "m.db", {1, 3});
        const fs::path image = stickRoot / "PIONEER" / "Artwork" / "00001" / "a1.jpg";
        fs::create_directories(image.parent_path());
        std::ofstream(image, std::ios::binary) << std::string("\xFF\xD8\xFF", 3) << "COVER";

        auto entry = [&](std::int64_t trackId, const fs::path &imageOnStick) {
            seabass::infrastructure::engine::ArtworkEntry e;
            e.trackId = trackId;
            e.imageOnStick = pathToUtf8(imageOnStick);
            return e;
        };
        const QString enginePath = pathToQString(library);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, {}, enginePath);
        auto result = runSaveLoop(
            {std::make_shared<RepairArtworkChange>(enginePath, entry(1, image), 3, true, nullptr),
             std::make_shared<RepairArtworkChange>(enginePath, entry(2, image), 3, false, nullptr),
             std::make_shared<RepairArtworkChange>(enginePath, entry(3, stickRoot / "gone.jpg"), 3, false, nullptr)},
            ctx);
        assert(result.error.isEmpty());
        assert(result.appliedIds.size() == 3);
        assert(result.skippedIds
               == (QStringList{RepairArtworkChange::idFor(2), RepairArtworkChange::idFor(3)}));
        assert(!seabass::testing::engineTrackArtworkHash(library / "Database2" / "m.db", 1).empty()
               && "the one repair did land");
        assert(seabass::testing::engineTrackArtworkHash(library / "Database2" / "m.db", 3).empty());
        std::cout << "case 18 (a cover that could not be given is not counted as given) OK\n";
    }

    // 19. An older library's row with an unreadable image kept in the
    //     database is repaired in place, through the real change: the
    //     database is backed up for Undo first, and the image lands in the
    //     row the track points at.
    {
        const fs::path stickRoot = root / "artwork-in-place";
        const fs::path library = stickRoot / "Engine Library";
        const fs::path database = library / "Database2" / "m.db";
        fs::create_directories(library / "Database2");
        seabass::testing::createEngineArtworkTables(database, {1});
        seabass::testing::setEngineDatabaseArtwork(database, 9, "934a576ac3a4a0ab6d66478652b9bb8b7ac68b82", "", {1});
        const fs::path image = stickRoot / "PIONEER" / "Artwork" / "00001" / "a9.jpg";
        fs::create_directories(image.parent_path());
        const std::string jpeg = std::string("\xFF\xD8\xFF", 3) + "RESCUED";
        std::ofstream(image, std::ios::binary) << jpeg;

        auto entry = [&](std::int64_t trackId) {
            seabass::infrastructure::engine::ArtworkEntry e;
            e.trackId = trackId;
            e.storage = seabass::infrastructure::engine::ArtworkStorage::InDatabaseUnreadable;
            e.imageOnStick = pathToUtf8(image);
            return e;
        };
        const QString enginePath = pathToQString(library);
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, {}, enginePath);
        auto result = runSaveLoop({std::make_shared<RepairArtworkChange>(enginePath, entry(1), 1, true, nullptr)}, ctx);
        assert(result.error.isEmpty());
        assert(result.appliedIds.size() == 1);
        assert(result.skippedIds.isEmpty());
        bool databaseBackedUp = false;
        for (const UndoableBackup &backup : result.backups) {
            databaseBackedUp = databaseBackedUp || backup.id.endsWith(QStringLiteral("-artwork-repair"));
        }
        assert(databaseBackedUp && "the database is backed up before the image is written into it");
        assert(seabass::testing::engineAlbumArtImage(database, 9) == jpeg);
        assert(seabass::testing::engineTrackAlbumArtId(database, 1) == 9);
        assert(seabass::testing::engineTrackArtworkHash(database, 1) == "934a576ac3a4a0ab6d66478652b9bb8b7ac68b82");
        std::cout << "case 19 (an unreadable image kept in the database is replaced in place, after a backup) OK\n";
    }

    // 20. #161, through the save: a OneLibrary write whose post-commit
    //     read-back cannot be made -- the read-back hook forces the verify
    //     connection's failure with SQLITE_BUSY, the result a lock held past
    //     the read's wait gives -- is "written, could not be checked". (A
    //     database that does not read as one at all is not "could not be
    //     made": case 21 below rolls that back.) The save must land (no
    //     rollback), the summary note must say the check could not be made
    //     in plain words, the change's own work after the OneLibrary write
    //     must still run, and a second OneLibrary write in the same save
    //     must still succeed: its staleness check must not take the first
    //     write for an outside change.
    {
        const fs::path stickRoot = root / "onelibrary-readback";
        const fs::path pioneerRoot = makeStick(stickRoot);
        const std::string dbPath =
            seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
            seabass::infrastructure::onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                    "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                    "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                    "outUsec integer);");
            db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
            db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3', '/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT');");
        }
        // A real analysis file holding other cues than the ones written
        // below, so the write changes it and the hook runs.
        const fs::path extPath = pioneerRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT";
        fs::create_directories(extPath.parent_path());
        fs::copy_file(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox"
                          / "USBANLZ" / "P009" / "00029C89" / "ANLZ0000.EXT",
                      extPath);
        const std::string filePath = pathToUtf8(stickRoot / "Contents" / "Test Track.mp3");
        const std::vector<seabass::domain::CuePoint> cues = {
            {seabass::domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
            {seabass::domain::CuePoint::Kind::Hot, 2, 5500.5, "#00FF00", ""},
            {seabass::domain::CuePoint::Kind::Memory, 0, 12345.0, "#0000FF", "breakdown"},
        };

        bool afterCueWrite = false;
        bool afterAnnotationWrite = false;
        const auto cueWrite = [&](SaveContext &c) {
            auto &writer = sharedOneLibraryWriter(c, pathToUtf8(pioneerRoot));
            // A read-back whose verify connection fails with SQLITE_BUSY,
            // as a lock held past the read's wait leaves it: the check
            // could not be made.
            writer.setReadBackHook([] {
                throw seabass::infrastructure::onelibrary::SqlCipherError(
                    "onelibrary: database is locked", seabass::infrastructure::onelibrary::SQLITE_BUSY);
            });
            writer.setBeforeCueFileWrite([&c](const std::string &file) { c.backupOnce(file, "onelibrary-cues"); });
            writer.writeCuesForPath(filePath, cues);
            // Reached only when the writer returns normally instead of
            // throwing out of the middle of this change.
            afterCueWrite = true;
        };
        const auto annotationWrite = [&](SaveContext &c) {
            sharedOneLibraryWriter(c, pathToUtf8(pioneerRoot)).writeAnnotationForPath(filePath, 5, "checked");
            afterAnnotationWrite = true;
        };

        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(pioneerRoot), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("onelibrary:cue", Behavior::Ok, log, cueWrite),
            std::make_shared<FakeChange>("onelibrary:annotation", Behavior::Ok, log, annotationWrite),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.error.isEmpty() && !result.rolledBack
               && "the save lands: the write committed, so it is not rolled back");
        assert(result.appliedIds == (QStringList{"onelibrary:cue", "onelibrary:annotation"})
               && "the second OneLibrary write of the same save succeeds too");
        assert(afterCueWrite && afterAnnotationWrite && "each change ran to its end");
        assert(result.notes.size() == 2);
        for (const QString &note : result.notes) {
            assert(note.contains(QStringLiteral("Device Library Plus"))
                   && note.contains(QStringLiteral("could not be read back to check"))
                   && "the note says it in plain words, without the technical detail");
        }
        // The cue write is on the stick: read the committed rows through
        // an independent connection.
        {
            seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
            seabass::infrastructure::onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            seabass::infrastructure::onelibrary::SqlCipherStatement count(
                db, "SELECT count(*) FROM cue WHERE content_id = 1");
            assert(count.step());
            assert(count.columnInt64(0) == 3 && "the cue rows landed");
            seabass::infrastructure::onelibrary::SqlCipherStatement rating(
                db, "SELECT rating, djComment FROM content WHERE content_id = 1");
            assert(rating.step());
            assert(rating.columnInt64(0) == 5 && rating.columnText(1) == "checked"
                   && "the second write landed too");
        }
        std::cout << "case 20 (#161: a read-back that cannot be made lands the save, unchecked, and the next "
                     "OneLibrary write still goes through) OK\n";
    }

    //     Issue #161, the other half of the split: a database damaged right
    //     after our own write -- the path swapped for unreadable bytes from
    //     the before-cue-file-write hook, which runs after the staleness
    //     check and the write connection's open, before the transaction, so
    //     the write commits while the verify connection gets SQLITE_NOTADB
    //     -- is a FAILED check, not a read-back that could not be made. The
    //     change throws, the save loop rolls the whole save back from its
    //     backup and reports the failure, as before #161. Red without the
    //     code split: the NOTADB was treated as "could not be made", so the
    //     save landed unchecked instead of failing.
    {
        const fs::path stickRoot = root / "onelibrary-damaged";
        const fs::path pioneerRoot = makeStick(stickRoot);
        const std::string dbPath =
            seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
            seabass::infrastructure::onelibrary::SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                    "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                    "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                    "outUsec integer);");
            db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
            db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3', '/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT');");
        }
        const fs::path extPath = pioneerRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT";
        fs::create_directories(extPath.parent_path());
        fs::copy_file(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox"
                          / "USBANLZ" / "P009" / "00029C89" / "ANLZ0000.EXT",
                      extPath);
        const std::string filePath = pathToUtf8(stickRoot / "Contents" / "Test Track.mp3");
        const std::vector<seabass::domain::CuePoint> cues = {
            {seabass::domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
            {seabass::domain::CuePoint::Kind::Memory, 0, 12345.0, "#0000FF", "breakdown"},
        };
        const std::string dbBefore = [&] {
            std::ifstream in(pathFromUtf8(dbPath), std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }();

        bool swapped = false;
        const auto cueWrite = [&](SaveContext &c) {
            auto &writer = sharedOneLibraryWriter(c, pathToUtf8(pioneerRoot));
            c.backupOnce(dbPath, "onelibrary-db");
#if defined(_WIN32)
            // Windows renames no file the writer holds open: the rename
            // threw in the hook, before the transaction, and the save rolled
            // back without a commit or a NOTADB, so every assert below held
            // for the wrong reason. The database is damaged in place instead,
            // from the read-back hook: after the write committed, before the
            // verify connection keys the path. Its first bytes (SQLCipher's
            // salt) overwritten, it reads as NOTADB (#161).
            writer.setReadBackHook([&dbPath, &swapped] {
                if (swapped) {
                    return;
                }
                swapped = true;
                std::fstream file(pathFromUtf8(dbPath), std::ios::in | std::ios::out | std::ios::binary);
                const std::string damage(100, 'x');
                file.write(damage.data(), 100);
                assert(file.good() && "the database is damaged in place");
            });
#else
            writer.setBeforeCueFileWrite([&dbPath, &swapped](const std::string &) {
                if (swapped) {
                    return;
                }
                swapped = true;
                // The path no longer names this database: what opens it
                // now reads it as NOTADB, not as a lock.
                fs::rename(pathFromUtf8(dbPath), pathFromUtf8(dbPath + ".kept"));
                std::ofstream out(pathFromUtf8(dbPath), std::ios::binary | std::ios::trunc);
                out << "not the database this writer opened";
            });
#endif
            writer.writeCuesForPath(filePath, cues);
        };

        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(pioneerRoot), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("onelibrary:cue", Behavior::Ok, log, cueWrite),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(!result.error.isEmpty() && "the save reports the failure");
        // The failed check itself, SQLite's NOTADB, not some earlier error
        // that would roll the save back as well.
        assert(swapped && "the database was damaged");
        if (!result.error.contains(QStringLiteral("not a database"))) {
            std::cerr << "case 21: the save failed for another reason: " << result.error.toStdString() << std::endl;
            assert(false && "the save fails on the NOTADB check");
        }
        assert(result.rolledBack && "the save is rolled back from its backup");
        assert(result.appliedIds.isEmpty() && "no change is reported as landed");
        assert(result.notes.isEmpty() && "nothing is reported as written-but-unchecked");
        // The rollback put the database back: the file at the path is the
        // one the save started from.
        const std::string dbAfter = [&] {
            std::ifstream in(pathFromUtf8(dbPath), std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }();
        assert(dbAfter == dbBefore && "the damaged database file was restored from the backup");
        std::cout << "case 21 (#161: a database damaged right after the write fails the save and is rolled back) OK\n";
    }

    // 22. (#425) A change not written because the stick held something else
    //     than it was chosen on is named apart: only those can be offered
    //     again. Not one left alone for another reason, nor a damaged row.
    //     A save that failed has everything still pending, so names none.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, nullptr, rb, {});
        const auto result = runSaveLoop({std::make_shared<FakeChange>("written", Behavior::Ok, log),
                                         std::make_shared<FakeChange>("skipped", Behavior::Skip, log),
                                         std::make_shared<FakeChange>("left", Behavior::LeaveAlone, log),
                                         std::make_shared<FakeChange>("damaged", Behavior::DamagedRow, log),
                                         std::make_shared<FakeChange>("changed-skipped", Behavior::SkipChanged, log),
                                         std::make_shared<FakeChange>("changed-left", Behavior::LeaveAloneChanged, log)},
                                        ctx);
        assert(result.error.isEmpty());
        assert(result.changedSinceStagedIds == (QStringList{"changed-skipped", "changed-left"}));
        assert(result.skippedIds.contains("changed-skipped") && result.skippedIds.contains("changed-left")
               && "and they are still skips");

        SaveContext refusing(token, noProgress, nullptr, rb, {});
        const auto failed = runSaveLoop({std::make_shared<FakeChange>("changed", Behavior::LeaveAloneChanged, log),
                                         std::make_shared<FakeChange>("fails", Behavior::Fail, log)},
                                        refusing);
        assert(!failed.error.isEmpty() && failed.changedSinceStagedIds.isEmpty());

        SaveContext failing(token, noProgress, nullptr, rb, {});
        failing.onFinish([](bool) { throw std::runtime_error("commit failed"); });
        const auto lost = runSaveLoop({std::make_shared<FakeChange>("changed", Behavior::LeaveAloneChanged, log)}, failing);
        assert(!lost.error.isEmpty() && lost.changedSinceStagedIds.isEmpty());
        std::cout << "case 22 (#425: what changed on the stick since it was chosen is named apart) OK\n";
    }

    fs::remove_all(root);
    std::cout << "edit_session_save_loop_test: all cases passed\n";
    return 0;
}
