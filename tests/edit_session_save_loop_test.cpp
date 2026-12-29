// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The save loop every LibraryEditSession runs: applies staged changes in
// order, stops between them on cancel or failure, runs the finish hooks
// regardless, and reports exactly which changes landed.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "engine_information_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::application::CancellationToken;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

enum class Behavior { Ok, Skip, Fail, Throw, CancelDuringApply };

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
    UnitPiece(QString id, QStringList units, Behavior behavior, Log &log)
        : FakeChange(std::move(id), behavior, log), m_units(std::move(units))
    {
    }
    QStringList unitKeys() const override { return m_units; }

private:
    QStringList m_units;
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
    BacksUpFiles(QString id, std::vector<std::string> files) : m_id(std::move(id)), m_files(std::move(files)) {}
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_files) {
            targets.push_back({file, "test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    QString m_id;
    std::vector<std::string> m_files;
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
    //     before it wrote goes back, and the message says what to do (#589).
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
        const auto write = [](const fs::path &file) {
            assert(seabass::infrastructure::writeFileDurablyAtomic(pathToUtf8(file), "written"));
        };
        const auto bytes = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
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
                fs::remove(note);
                fs::create_directories(note / "in the way");  // a folder where the note has to go
                c.backupOnce(pathToUtf8(later), "later");
                laterWritten = true;
                write(later);
            }),
        };
        const auto result = runSaveLoop(changes, ctx);
        std::cout << "  says: " << result.error.toStdString() << "\n";
        assert(!laterWritten && result.failedId == "b" && result.appliedIds.isEmpty() && result.rolledBack);
        assert(result.error.contains(QStringLiteral("could not be written to the stick"))
               && result.error.contains(QStringLiteral("The save did not go on"))
               && result.error.contains(QStringLiteral("then save again")));
        assert(bytes(earlier) == "earlier" && bytes(later) == "later" && result.backups.empty());
        fs::remove_all(note);
        fs::remove(earlier);
        fs::remove(later);
        std::cout << "case 5b (no note for a second record: the save goes back) OK\n";
    }

    // 6. shared<T>() creates a per-save resource once and hands the same
    //    one to every change.
    {
        Log log;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, rb, {});
        int created = 0;
        Counter *seen = nullptr;
        auto use = [&](SaveContext &c) {
            Counter &counter = c.shared<Counter>("counter", [&]() {
                created++;
                return std::make_unique<Counter>();
            });
            counter.uses++;
            assert(seen == nullptr || seen == &counter);
            seen = &counter;
        };
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<FakeChange>("a", Behavior::Ok, log, use),
            std::make_shared<FakeChange>("b", Behavior::Ok, log, use),
            std::make_shared<FakeChange>("c", Behavior::Ok, log, use),
        };
        runSaveLoop(changes, ctx);
        assert(created == 1 && seen && seen->uses == 3);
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
        for (const UndoableBackup &backup : result.backups) {
            engineBackedUp = engineBackedUp || backup.id.endsWith(QStringLiteral("-engine-import-counter"));
        }
        assert(engineBackedUp && "and it is backed up with the save, so Undo Last Save puts it back too");
    }
    std::cout << "case 9 (a save that moves the pdb sequence carries it into Engine, scratch and direct) OK\n";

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

    fs::remove_all(root);
    std::cout << "edit_session_save_loop_test: all cases passed\n";
    return 0;
}
