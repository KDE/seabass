// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A library file another program has open while Seabass replaces it (#271).
//
// Windows refuses that. Open for a moment (700 ms), an undo, a large save
// and a rollback wait for it and work. Open for good, the undo and the
// large save go back whole and name the file that is open.
//
// On Windows the file is really open. Elsewhere, where an open file can be
// replaced, the refusal comes from fileIsOpenForTesting().

#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << "\n";
    failures += ok ? 0 : 1;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

constexpr auto ForGood = std::chrono::milliseconds::max();

// Another program with `file` open: for `time`, or for as long as this lives.
class OpenElsewhere
{
public:
    OpenElsewhere(const fs::path &file, std::chrono::milliseconds time)
    {
#if defined(_WIN32)
        m_in = std::make_unique<std::ifstream>(file, std::ios::binary);
#else
        infrastructure::fileIsOpenForTesting() = [this, held = pathToUtf8(file)](const std::string &path) {
            return m_open && path == held;
        };
#endif
        if (time != ForGood) {
            m_close = std::thread([this, time] {
                std::this_thread::sleep_for(time);
                close();
            });
        }
    }
    ~OpenElsewhere()
    {
        if (m_close.joinable()) {
            m_close.join();
        }
        close();
        infrastructure::fileIsOpenForTesting() = nullptr;
    }

private:
    void close()
    {
        m_in.reset();
        m_open = false;
    }
    std::atomic<bool> m_open{true};
    std::unique_ptr<std::ifstream> m_in;
    std::thread m_close;
};

class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, std::string format, std::string file, std::function<ChangeOutcome(SaveContext &)> run)
        : m_id(std::move(id)), m_format(std::move(format)), m_file(std::move(file)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {QString::fromStdString(m_format)}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_file, "open-file-test"}}; }
    ChangeOutcome apply(SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    std::string m_format;
    std::string m_file;
    std::function<ChangeOutcome(SaveContext &)> m_run;
};

// A stick with both libraries, each "before".
struct Stick
{
    fs::path root;
    fs::path pioneer = root / "PIONEER";
    fs::path engine = root / "Engine Library";
    fs::path pdb = pioneer / "rekordbox" / "export.pdb";
    fs::path db = engine / "Database2" / "m.db";
    std::string dbBefore = std::string(1024 * 1024, 'm');

    explicit Stick(const std::string &name) : root(testing::scratchRoot() / ("seabass_open_file_" + name))
    {
        fs::remove_all(root);
        write(pdb, "pdb before");
        write(db, dbBefore);
    }
    ~Stick()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    SaveLoopResult save(const std::vector<std::shared_ptr<PendingChange>> &changes) const
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(pioneer),
                        pathToQString(engine));
        return runSaveLoop(changes, ctx);
    }
    bool before() const { return read(pdb) == "pdb before" && read(db) == dbBefore; }
};

// rekordbox written in place, and Engine through a scratch copy swapped in.
SaveLoopResult largeSave(const Stick &stick)
{
    return stick.save({
        std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
            write(stick.pdb, "pdb after");
            return ChangeOutcome::success();
        }),
        std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &ctx) {
            auto &session = ctx.shared<FormatWriteSession>("engine", [&]() {
                return std::make_unique<FormatWriteSession>("engine", pathToUtf8(stick.engine), 1000, "test", ctx);
            });
            check(session.usesScratch(), "the large save writes a scratch copy");
            write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", "db after");
            session.noteItemApplied();
            return ChangeOutcome::success();
        }),
    });
}

// Engine written in place by a change that lands, then a change that fails
// with m.db open for `time`: the rollback has to replace it.
SaveLoopResult failingSave(const Stick &stick, std::chrono::milliseconds time)
{
    std::unique_ptr<OpenElsewhere> open;
    return stick.save({
        std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &) {
            write(stick.db, "db after");
            return ChangeOutcome::success();
        }),
        std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
            write(stick.pdb, "pdb after");
            open = std::make_unique<OpenElsewhere>(stick.db, time);
            return ChangeOutcome::failure("refused on purpose");
        }),
    });
}

// Undo of a save that wrote both libraries, with m.db open for `time`.
SaveLoopResult undo(const Stick &stick, std::chrono::milliseconds time)
{
    const fs::path dir = stick.root / "Seabass" / "backups";
    infrastructure::backup::FilesystemBackupStore store(pathToUtf8(dir));
    // Restored last record first: export.pdb goes back, then m.db.
    const std::string engine = store.backup({pathToUtf8(stick.db)}, "engine").id;
    const std::string rekordbox = store.backup({pathToUtf8(stick.pdb)}, "rekordbox").id;
    write(stick.pdb, "pdb saved");
    write(stick.db, "db saved");
    const OpenElsewhere open(stick.db, time);
    return stick.save({std::make_shared<RestoreBackupsChange>(
        std::vector<UndoableBackup>{{pathToQString(dir), QString::fromStdString(engine)},
                                    {pathToQString(dir), QString::fromStdString(rekordbox)}})});
}

}  // namespace

int main()
{
    const auto named = [](const SaveLoopResult &result) {
        return result.error.contains("m.db") && result.error.contains("another program has it open");
    };
    {
        const Stick stick("undo");
        const SaveLoopResult result = undo(stick, 700ms);
        check(result.error.isEmpty() && stick.before(), "an undo waits for m.db: " + result.error.toStdString());
    }
    {
        const Stick stick("undo_for_good");
        const SaveLoopResult result = undo(stick, ForGood);
        check(named(result) && !result.error.contains("MB free"), "an undo names the open file: " + result.error.toStdString());
        check(result.rolledBack && read(stick.pdb) == "pdb saved" && read(stick.db) == "db saved", "and goes back whole");
    }
    {
        const Stick stick("large");
        const OpenElsewhere open(stick.db, 700ms);
        const SaveLoopResult result = largeSave(stick);
        check(result.error.isEmpty() && read(stick.pdb) == "pdb after" && read(stick.db) == "db after",
              "a large save waits for m.db: " + result.error.toStdString());
    }
    {
        const Stick stick("large_for_good");
        const OpenElsewhere open(stick.db, ForGood);
        const SaveLoopResult result = largeSave(stick);
        check(result.error.contains("engine database") && result.error.contains("another program has it open"),
              "a large save names the open library: " + result.error.toStdString());
        check(result.rolledBack && stick.before(), "and goes back whole");
    }
    {
        const Stick stick("rollback");
        const SaveLoopResult result = failingSave(stick, 700ms);
        check(result.rolledBack && stick.before(), "a rollback waits for m.db: " + result.error.toStdString());
    }
    {
        const Stick stick("rollback_for_good");
        const SaveLoopResult result = failingSave(stick, ForGood);
        check(!result.rolledBack && named(result) && result.error.contains("Undo Last Save"),
              "a rollback that cannot says why: " + result.error.toStdString());
    }
    {
        // A folder in the way is no open file: refused at once.
        const Stick stick("folder");
        const fs::path folder = stick.root / "folder";
        write(folder / "file", "x");
        const auto started = Clock::now();
        check(!infrastructure::writeFileDurablyAtomic(pathToUtf8(folder), "data"), "a folder is not replaced");
        check(Clock::now() - started < 2s && !infrastructure::lastReplaceFoundFileOpen(), "and not waited for");
    }
    {
        const Stick stick("gui");
        const OpenElsewhere open(stick.db, ForGood);
        bool written = true;
        bool foundOpen = false;
        const auto started = Clock::now();
        std::thread([&] {
            infrastructure::neverWaitOnThisThread();
            written = infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "data");
            foundOpen = infrastructure::lastReplaceFoundFileOpen();
        }).join();
        check(!written && foundOpen && Clock::now() - started < 2s, "the GUI thread does not wait");
    }
    {
        // The real writer of export.pdb, which replaces it itself.
        const Stick stick("pdb_for_good");
        fs::copy_file(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/anonymized_library/rekordbox/rekordbox/export.pdb",
                      stick.pdb, fs::copy_options::overwrite_existing);
        const std::string bytes = read(stick.pdb);
        infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pdb));
        bool edited = false;
        for (uint32_t id = 1; id < 5000 && !edited; ++id) {
            std::string refusal;
            edited = writer.setTrackComment(id, "open", &refusal);
        }
        check(edited, "a comment is changed in export.pdb");
        const OpenElsewhere open(stick.pdb, ForGood);
        check(!writer.commit() && writer.commitRefusal().find("export.pdb") != std::string::npos
                  && writer.commitRefusal().find("another program has it open") != std::string::npos,
              "export.pdb open for good is named: " + writer.commitRefusal());
        check(read(stick.pdb) == bytes, "and left as it was");
    }
    {
        // Written by the other program while Seabass waits for it.
        const Stick stick("changed");
        std::atomic<int> asked{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(stick.db) || ++asked > 6) {
                return false;
            }
            if (asked == 4) {
                write(stick.db, "theirs");
            }
            return true;
        };
        check(!infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "ours") && read(stick.db) == "theirs"
                  && infrastructure::lastReplaceNote().find("changed it") != std::string::npos,
              "a file changed meanwhile is not replaced" + infrastructure::lastReplaceNote());
        asked = 0;
        write(stick.db, stick.dbBefore);
        check(infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "ours", infrastructure::WhenOpen::WaitAndReplace)
                  && read(stick.db) == "ours",
              "a rollback replaces it all the same");
        infrastructure::fileIsOpenForTesting() = nullptr;
    }
    {
        const Stick stick("cache");
        const OpenElsewhere open(stick.db, ForGood);
        const auto started = Clock::now();
        check(!infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "data", infrastructure::WhenOpen::Fail)
                  && Clock::now() - started < 2s,
              "a cache is not waited for");
    }
    {
        // A cover the failed change created, with a virus scanner on it.
        const Stick stick("created");
        const fs::path cover = stick.pioneer / "cover.jpg";
        std::unique_ptr<OpenElsewhere> open;
        const SaveLoopResult result =
            stick.save({std::make_shared<ScriptedChange>("cover", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &ctx) {
                ctx.protectForThisChange(pathToUtf8(cover));
                write(cover, "cover");
                open = std::make_unique<OpenElsewhere>(cover, 700ms);
                return ChangeOutcome::failure("refused on purpose");
            })});
        check(result.rolledBack && !fs::exists(cover), "a rollback waits to remove a file: " + result.error.toStdString());
    }
    const auto writesBoth = [](const Stick &stick, bool &ran) {
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const fs::path &file : {stick.db, stick.pdb}) {
            changes.push_back(std::make_shared<ScriptedChange>(
                QString::fromStdString(pathToUtf8(file.filename())), "engine", pathToUtf8(file), [file, &ran](SaveContext &) {
                    ran = true;
                    write(file, "after");
                    return ChangeOutcome::success();
                }));
        }
        return changes;
    };
    {
        // Unreadable, and nobody has it open: an undo record with nothing
        // in it would empty the file.
        const Stick stick("unreadable");
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) { return path == pathToUtf8(stick.pdb); };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        check(result.error.contains("could not read") && result.error.contains("export.pdb"),
              "a file that cannot be read stops the save: " + result.error.toStdString());
        check(!ran && stick.before(), "with nothing written");
        infrastructure::backup::FilesystemBackupStore store(pathToUtf8(stick.root / "Seabass" / "backups"));
        check(store.list().empty(), "and no undo record left");
    }
    // export.pdb held with no sharing while the files are copied, and m.db,
    // copied already, written meanwhile by the other program.
    const auto holdAndChange = [](const Stick &stick, std::atomic<int> &asked) {
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(stick.pdb)) {
                return false;
            }
            if (++asked == 2) {
                write(stick.db, "theirs");
            }
            return asked < 4;
        };
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(stick.pdb) && asked < 4;
        };
    };
    const auto letGo = [] {
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
    };
    {
        const Stick stick("changed_while_backed_up");
        std::atomic<int> asked{0};
        holdAndChange(stick, asked);
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(result.error.contains("m.db was changed by another program"),
              "changed while the undo copy waited, the save stops: " + result.error.toStdString());
        check(!ran && read(stick.db) == "theirs" && read(stick.pdb) == "pdb before", "with nothing written");
        infrastructure::backup::FilesystemBackupStore store(pathToUtf8(stick.root / "Seabass" / "backups"));
        check(store.list().empty(), "and no undo record of two states");
    }
    {
        const Stick stick("changed_while_set_aside");
        std::atomic<int> asked{0};
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(stick.pioneer),
                        pathToQString(stick.engine));
        holdAndChange(stick, asked);
        std::string error;
        try {
            ctx.beginChange({{pathToUtf8(stick.db), "test"}, {pathToUtf8(stick.pdb), "test"}});
        } catch (const std::exception &e) {
            error = e.what();
        }
        letGo();
        check(error.find("m.db was changed by another program") != std::string::npos,
              "changed while the rollback copy waited, the change stops: " + error);
        ctx.rollBackChange();
        ctx.rollBackSave();
        check(read(stick.db) == "theirs" && read(stick.pdb) == "pdb before", "and going back leaves the other program's m.db");
    }
    {
        // The same wait with nothing changed, and the save goes through.
        const Stick stick("held_while_backed_up");
        std::atomic<int> asked{2};
        holdAndChange(stick, asked);
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(result.error.isEmpty() && asked >= 4 && read(stick.db) == "after" && read(stick.pdb) == "after",
              "held while it is copied, the save carries on: " + result.error.toStdString());
    }
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
