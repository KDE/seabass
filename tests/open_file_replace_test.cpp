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

#include <algorithm>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/path_key.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/content_stamp.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/settle_for_put_back.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/whole_file.hpp"
#include "one_time_step.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

// The times of the stick as FAT and exFAT keep them under Windows while a
// program has the file open (#520): an hour old, and a write leaves them as
// they are. Until moves(): the program let go, and the time moved.
class TimeStays
{
public:
    TimeStays() : m_old(fs::file_time_type::clock::now() - 1h)
    {
        infrastructure::fileTimeHooksForTesting() = {
            [this](const fs::path &, fs::file_time_type) { return m_moved ? m_old + 10s : m_old; }, {}};
    }
    ~TimeStays() { infrastructure::fileTimeHooksForTesting() = {}; }
    void moves() { m_moved = true; }
    TimeStays(const TimeStays &) = delete;
    TimeStays &operator=(const TimeStays &) = delete;

private:
    fs::file_time_type m_old;
    std::atomic<bool> m_moved{false};
};

// A program Windows names as having `file` open (#520), shared as SQLite
// shares it: it refuses no read and no replace here, only the question to
// Windows tells of it.
class NamedHolder
{
public:
    NamedHolder(fs::path file, std::string name, bool open = true) : m_file(std::move(file)), m_name(std::move(name)), m_open(open)
    {
        infrastructure::whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            if (pathFromUtf8(path) != m_file) {
                return std::nullopt;
            }
            if (m_cannotTell) {
                return infrastructure::FileHolders{infrastructure::FileHolders::Answer::CannotTell, {}};
            }
            if (!m_open) {
                return std::nullopt;
            }
            return infrastructure::FileHolders{infrastructure::FileHolders::Answer::Others, {{4242, m_name}}};
        };
    }
    ~NamedHolder()
    {
        if (m_later.joinable()) {
            m_later.join();
        }
        infrastructure::whoHasOpenForTesting() = nullptr;
        if (m_refuses) {
            infrastructure::fileIsOpenForTesting() = nullptr;
        }
    }
    // As SQLite has it on Windows: shared for reading and writing, not for
    // deleting, so a replace over it fails while it is open.
    void refusesReplace()
    {
        m_refuses = true;
        infrastructure::fileIsOpenForTesting() = [this](const std::string &path) {
            if (!m_open || pathFromUtf8(path) != m_file) {
                return false;
            }
            // Asked as a replace was refused: the hold runs from the first one.
            std::function<void()> start;
            {
                const std::lock_guard<std::mutex> lock(m_armedLock);
                start = std::exchange(m_armed, nullptr);
            }
            if (start) {
                start();
            }
            return true;
        };
    }
    // Lets go `time` after the first replace it refuses from now on (with
    // refusesReplace()), having done `first`: however long the save takes
    // to its first try, it finds the file held.
    void letsGoAfterARefusal(std::chrono::milliseconds time, std::function<void()> first = {})
    {
        const std::lock_guard<std::mutex> lock(m_armedLock);
        m_armed = [this, time, first = std::move(first)]() mutable { letsGoAfter(time, std::move(first)); };
    }
    void open() { m_open = true; }
    void close() { m_open = false; }
    // Windows can't say who has it (a network drive, an old FAT driver):
    // whether it is open or not.
    void cannotTell(bool cannot) { m_cannotTell = cannot; }
    // Lets go after `time`, having done `first`.
    void letsGoAfter(std::chrono::milliseconds time, std::function<void()> first = {})
    {
        m_later = std::thread([this, time, first = std::move(first)] {
            std::this_thread::sleep_for(time);
            if (first) {
                first();
            }
            close();
        });
    }

private:
    fs::path m_file;
    std::string m_name;
    std::atomic<bool> m_open;
    std::atomic<bool> m_cannotTell{false};
    bool m_refuses = false;
    std::thread m_later;
    std::mutex m_armedLock;
    std::function<void()> m_armed;
};

// Another program that has `file` open and shares it, on FAT or exFAT under
// Windows (#577): the time stays an old one while it writes and moves as it
// lets go. That falls between two questions of Seabass's: right after the
// `nth` look at the file's time since open(), or right before the `nth`
// question who has it open. `theirs`: what it writes then, if anything.
class LetsGoBetween
{
public:
    enum class When { AfterALook, BeforeAQuestion };
    // `ago`: how old its time is; below zero it is ahead of the clock.
    LetsGoBetween(fs::path file, When when, int nth, std::string theirs, std::chrono::hours ago = 1h)
        : m_file(std::move(file)), m_when(when), m_nth(nth), m_theirs(std::move(theirs)), m_old(fs::file_time_type::clock::now() - ago)
    {
        infrastructure::fileTimeHooksForTesting() = {[this](const fs::path &path, fs::file_time_type real) {
            const std::lock_guard<std::recursive_mutex> lock(m_lock);
            // By its name: on Windows the path comes with a prefix.
            if (path.filename() != m_file.filename()) {
                return real;
            }
            const auto time = m_letGo ? m_old + 10s : m_old;
            count(When::AfterALook);
            return time;
        }, {}};
        infrastructure::whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            const std::lock_guard<std::recursive_mutex> lock(m_lock);
            if (pathFromUtf8(path) != m_file) {
                return std::nullopt;
            }
            count(When::BeforeAQuestion);
            using infrastructure::FileHolders;
            return m_open ? FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}} : FileHolders{FileHolders::Answer::Nobody, {}};
        };
        // Shared as SQLite does, not for deleting: refuses a replace.
        infrastructure::fileIsOpenForTesting() = [this](const std::string &path) {
            const std::lock_guard<std::recursive_mutex> lock(m_lock);
            return m_open && m_refuses && pathFromUtf8(path) == m_file;
        };
        // The question about a file that is no library file.
        infrastructure::openWithoutSharingForTesting() = [this](const std::string &path) -> std::optional<bool> {
            const std::lock_guard<std::recursive_mutex> lock(m_lock);
            if (pathFromUtf8(path) != m_file) {
                return std::nullopt;
            }
            count(When::BeforeAQuestion);
            return m_open;
        };
    }
    ~LetsGoBetween()
    {
        infrastructure::fileTimeHooksForTesting() = {};
        infrastructure::whoHasOpenForTesting() = nullptr;
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::openWithoutSharingForTesting() = nullptr;
    }
    LetsGoBetween(const LetsGoBetween &) = delete;
    LetsGoBetween &operator=(const LetsGoBetween &) = delete;
    void open(bool refusesReplace = false)
    {
        const std::lock_guard<std::recursive_mutex> lock(m_lock);
        m_open = true;
        m_refuses = refusesReplace;
    }
    bool letGo() const { return m_letGo; }
    fs::file_time_type time() const { return m_old; }

private:
    void count(When what)
    {
        if (!m_open || what != m_when || ++m_seen < m_nth) {
            return;
        }
        if (!m_theirs.empty()) {
            write(m_file, m_theirs);
        }
        m_letGo = true;
        m_open = false;
    }
    fs::path m_file;
    When m_when;
    int m_nth;
    std::string m_theirs;
    fs::file_time_type m_old;
    std::recursive_mutex m_lock;
    int m_seen = 0;
    bool m_open = false;
    bool m_refuses = false;
    std::atomic<bool> m_letGo{false};
};

// Another program that opens `file` as Seabass is about to try something with
// it, the `nth` time since arm(), and refuses that and `tries` more. Then it
// has written `theirs` and lets go; the time moves only with that (#577).
class OpensBeforeATry
{
public:
    OpensBeforeATry(fs::path file, int nth, int tries, std::string theirs)
        : m_file(std::move(file)), m_nth(nth), m_tries(tries), m_theirs(std::move(theirs)), m_old(fs::file_time_type::clock::now() - 1h)
    {
        infrastructure::fileTimeHooksForTesting() = {[this](const fs::path &path, fs::file_time_type real) {
            // The old time from the start, not from arm() on: nobody writes then.
            return path.filename() != m_file.filename() ? real : m_letGo ? m_old + 10s : m_old;
        }, {}};
        infrastructure::whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            using infrastructure::FileHolders;
            if (pathFromUtf8(path) != m_file) {
                return std::nullopt;
            }
            return m_open ? FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}} : FileHolders{FileHolders::Answer::Nobody, {}};
        };
        infrastructure::openWithoutSharingForTesting() = [this](const std::string &path) -> std::optional<bool> {
            return pathFromUtf8(path) == m_file ? std::optional(m_open) : std::nullopt;
        };
        infrastructure::fileIsOpenForTesting() = [this](const std::string &path) {
            if (!m_armed || m_letGo || pathFromUtf8(path) != m_file || ++m_asked < m_nth) {
                return false;
            }
            m_open = m_asked <= m_nth + m_tries;
            if (!m_open) {
                write(m_file, m_theirs);
                m_letGo = true;
            }
            return m_open;
        };
    }
    ~OpensBeforeATry()
    {
        infrastructure::fileTimeHooksForTesting() = {};
        infrastructure::whoHasOpenForTesting() = nullptr;
        infrastructure::openWithoutSharingForTesting() = nullptr;
        infrastructure::fileIsOpenForTesting() = nullptr;
    }
    OpensBeforeATry(const OpensBeforeATry &) = delete;
    OpensBeforeATry &operator=(const OpensBeforeATry &) = delete;
    void arm() { m_armed = true; }
    bool letGo() const { return m_letGo; }

private:
    fs::path m_file;
    int m_nth;
    int m_tries;
    std::string m_theirs;
    fs::file_time_type m_old;
    int m_asked = 0;
    bool m_armed = false;
    bool m_open = false;
    bool m_letGo = false;
};

// A log SQLite would play into the database beside it: a journal is one by
// its first bytes only.
std::string logBytes(const fs::path &log, const std::string &text)
{
    static const std::string Magic("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7", 8);
    return (pathToUtf8(log).ends_with("-journal") ? Magic : std::string()) + text;
}

// Another program that shares `held` with nobody for `time`, and writes
// "theirs" into `changes` after 300 ms, when there is one. On Windows it
// really has the file, and writes it through its own handle.
class HeldAndChanged
{
public:
    // `fromFirstAsk`: the times run from when Seabass first asks about the
    // file, not from when this was made. For whatever Seabass still does
    // before it looks, a rollback that follows or the new content flushed
    // beside the file: a slow machine may look later than any time from the
    // start, and a change made before Seabass looks at all is not one it can
    // tell from its own.
    // `itsLog`: a log it writes as well, right before `changes`.
    // `alsoHeld`: held in the same way, for as long, and not written.
    HeldAndChanged(const fs::path &held, const fs::path &changes, std::chrono::milliseconds time = 800ms,
                   bool fromFirstAsk = false, const fs::path &itsLog = {}, const fs::path &alsoHeld = {})
        : m_asked(!fromFirstAsk)
    {
#if defined(_WIN32)
        m_handle = CreateFileW(held.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(m_handle != INVALID_HANDLE_VALUE, "the other program has " + pathToUtf8(held.filename()));
        if (!alsoHeld.empty()) {
            m_also = CreateFileW(alsoHeld.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(m_also != INVALID_HANDLE_VALUE, "and " + pathToUtf8(alsoHeld.filename()));
        }
#endif
        // Elsewhere the hooks are the other program's open file. On Windows
        // the handle is the real one, so they only note the first ask and
        // answer "no" (the real check gives the true answer).
        const auto isHeld = [this, held, alsoHeld](const std::string &path) {
            // The same file by `/` or by `\` is the same file on Windows.
            const bool same = pathFromUtf8(path) == held || (!alsoHeld.empty() && pathFromUtf8(path) == alsoHeld);
#if defined(_WIN32)
            return same;
#else
            return m_open && same;
#endif
        };
        const auto answer = [this, isHeld](const std::string &path) {
            const bool held = isHeld(path);
            m_asked = m_asked || held;
#if defined(_WIN32)
            return false;
#else
            return held;
#endif
        };
        infrastructure::fileIsOpenForTesting() = answer;
        infrastructure::fileIsUnreadableForTesting() = answer;
        m_thread = std::thread([this, held, changes, time, itsLog] {
            while (!m_asked && !m_stop) {
                std::this_thread::sleep_for(5ms);
            }
            if (!m_asked) {
                close();
                return;
            }
            std::this_thread::sleep_for(300ms);
            if (!itsLog.empty()) {
                write(itsLog, logBytes(itsLog, "their log"));
            }
            if (changes == held) {
                writeHeld(held);
            } else if (!changes.empty()) {
                write(changes, "theirs");
            }
            for (auto left = time - 300ms; left > 0ms && !m_stop; left -= 20ms) {
                std::this_thread::sleep_for(20ms);
            }
            close();
        });
    }
    ~HeldAndChanged()
    {
        m_stop = true;
        m_thread.join();
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
    }

private:
#if defined(_WIN32)
    void writeHeld(const fs::path &)
    {
        DWORD written = 0;
        SetFilePointer(m_handle, 0, nullptr, FILE_BEGIN);
        WriteFile(m_handle, "theirs", 6, &written, nullptr);
        SetEndOfFile(m_handle);
        FlushFileBuffers(m_handle);
    }
    void close()
    {
        CloseHandle(m_handle);
        if (m_also != INVALID_HANDLE_VALUE) {
            CloseHandle(m_also);
        }
    }
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    HANDLE m_also = INVALID_HANDLE_VALUE;
#else
    void writeHeld(const fs::path &held) { write(held, "theirs"); }
    void close() { m_open = false; }
#endif
    std::atomic<bool> m_open{true};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_asked;
    std::thread m_thread;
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
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_file, "open-file-test", true}}; }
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

    // `change`, in a save that backs up both libraries as an import does: an
    // undo that removes a song looks into every library its save did not
    // back up (#640), and these two do not read.
    std::vector<std::shared_ptr<PendingChange>> withLibraries(std::shared_ptr<PendingChange> change) const
    {
        const auto nothing = [](SaveContext &) { return ChangeOutcome::success(); };
        return {std::move(change), std::make_shared<ScriptedChange>("the pdb", "rekordbox", pathToUtf8(pdb), nothing),
                std::make_shared<ScriptedChange>("the db", "engine", pathToUtf8(db), nothing)};
    }
};

// A pull: what is on the stick goes from `from` to `to`. Not the folder
// itself: the save has its log open in there, and Windows renames no folder
// with an open file in it. Nor may one be open in what is moved; where
// there is a /proc, that is looked at.
void moveStick(const fs::path &from, const fs::path &to)
{
    std::error_code ec;
    fs::create_directories(to, ec);
    for (const char *name : {"PIONEER", "Engine Library", "Contents"}) {
        if (!fs::exists(from / name, ec)) {
            continue;
        }
        const std::string inside = pathToUtf8(fs::weakly_canonical(from / name, ec)) + "/";
        for (fs::directory_iterator fd("/proc/self/fd", ec), end; !ec && fd != end; fd.increment(ec)) {
            std::error_code gone;
            const std::string open = pathToUtf8(fs::read_symlink(fd->path(), gone)) + "/";
            if (open.starts_with(inside)) {
                check(false, open + " is open in a folder to be moved");
            }
        }
        ec.clear();
        fs::rename(from / name, to / name, ec);
        if (ec) {
            check(false, "could not move " + pathToUtf8(from / name) + " to " + pathToUtf8(to) + ": " + ec.message());
        }
    }
}

// rekordbox written in place, and Engine through a scratch copy swapped in.
SaveLoopResult largeSave(const Stick &stick, const std::function<void()> &beforeCommit = {})
{
    return stick.save({
        std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
            write(stick.pdb, "pdb after");
            return ChangeOutcome::success();
        }),
        std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &ctx) {
            auto &session = sharedFormatWriteSession(ctx, "engine", pathToUtf8(stick.engine), 1000, "test");
            check(session.usesScratch(), "the large save writes a scratch copy");
            write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", "db after");
            session.noteItemApplied();
            if (beforeCommit) {
                beforeCommit();
            }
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
    const auto named = [](const SaveLoopResult &result, const char *what) {
        return result.error.contains(what) && result.error.contains("another program has it open");
    };
    {
        const Stick stick("undo");
        const SaveLoopResult result = undo(stick, 700ms);
        check(result.error.isEmpty() && stick.before(), "an undo waits for m.db: " + result.error.toStdString());
    }
    {
        const Stick stick("undo_for_good");
        const SaveLoopResult result = undo(stick, ForGood);
        check(named(result, "the Engine library could not be put back: ") && !result.error.contains("MB free"),
              "an undo names the open file: " + result.error.toStdString());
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
        check(!result.rolledBack && named(result, "the Engine library could not be put back: ")
                  && result.error.contains("Undo Last Save"),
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
        check(writer.commitRefusal().ends_with("close that program and save again"), "with what to do");
        check(read(stick.pdb) == bytes, "and left as it was");
    }
    // Files it cannot start from say which they are.
    {
        const Stick stick("pdb_not_whole");
        const auto said = [&] {
            try {
                infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pdb));
            } catch (const std::exception &e) {
                return std::string(e.what());
            }
            return std::string("(opened)");
        };
        write(stick.pdb, "");
        check(said().find("file too small to hold a root header") != std::string::npos, "an empty export.pdb: " + said());
#if defined(__linux__)
        fs::remove(stick.pdb);
        fs::create_symlink("/proc/version", stick.pdb);
        const std::string part = said();
        check(part.find("could not read all of") != std::string::npos && part.find(" bytes came, its size is 0; ") != std::string::npos
                  && part.ends_with("check the stick and save again"),
              "one that reads other than its size: " + part);
#endif
    }
    // The re-read before that write. Whatever stops it, nothing is written.
    {
        enum class Why { HeldForGood, HeldShortly, Gone, Short, Changed };
        for (const Why why : {Why::HeldForGood, Why::HeldShortly, Why::Gone, Why::Short, Why::Changed}) {
#if !defined(__linux__)
            if (why == Why::Short) {
                continue;  // no file here that reads other than its size says
            }
#endif
            const Stick stick("pdb_read_again");
            fs::copy_file(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/anonymized_library/rekordbox/rekordbox/export.pdb",
                          stick.pdb, fs::copy_options::overwrite_existing);
            const std::string bytes = read(stick.pdb);
            infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(stick.pdb));
            bool edited = false;
            for (uint32_t id = 1; id < 5000 && !edited; ++id) {
                std::string refusal;
                edited = writer.setTrackComment(id, "again", &refusal);
            }
            check(edited, "a comment is changed in export.pdb");
            std::string theirs = bytes;
            std::optional<infrastructure::NeverWait> atOnce;
            int tries = 0;
            if (why == Why::HeldForGood || why == Why::HeldShortly) {
                const auto held = [&, shortly = why == Why::HeldShortly](const std::string &path) {
                    return path == pathToUtf8(stick.pdb) && (!shortly || ++tries < 6);
                };
                infrastructure::fileIsUnreadableForTesting() = held;
                infrastructure::fileIsOpenForTesting() = held;
                if (why == Why::HeldForGood) {
                    atOnce.emplace();
                }
            } else if (why == Why::Gone) {
                fs::remove(stick.pdb);
            } else if (why == Why::Short) {
                // Says it holds nothing, and reads as something.
                fs::remove(stick.pdb);
                fs::create_symlink("/proc/version", stick.pdb);
            } else {
                theirs[theirs.size() / 2] = static_cast<char>(theirs[theirs.size() / 2] ^ 0x5a);
                write(stick.pdb, theirs);
            }
            const bool written = writer.commit();
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::fileIsOpenForTesting() = nullptr;
            const std::string said = writer.commitRefusal();
            const auto says = [&said](const char *part) { return said.find(part) != std::string::npos; };
            const bool unread = says("export.pdb could not be read again before writing it, so it was not written");
            switch (why) {
            case Why::HeldForGood:
                check(!written && unread && says("another program has it open, close that program and save again")
                          && read(stick.pdb) == bytes,
                      "held as it is read again: " + said);
                break;
            case Why::HeldShortly:
                check(written && tries > 1 && read(stick.pdb) != bytes, "let go of, it is read and written: " + said);
                break;
            case Why::Gone:
                check(!written && unread && says("check the stick and save again") && !says("another program")
                          && !fs::exists(stick.pdb),
                      "not there any more: " + said);
                break;
            case Why::Short:
                check(!written && unread && says("check the stick and save again") && fs::is_symlink(stick.pdb),
                      "a read that does not fit its size is no content: " + said);
                break;
            case Why::Changed:
                check(!written && says("changed on the stick after Seabass read it")
                          && says("open the stick again to see what is on it now") && read(stick.pdb) == theirs,
                      "changed: " + said);
                break;
            }
            check(!fs::exists(pathToUtf8(stick.pdb) + ".tmp-seabass-write"), "no temporary file is left");
        }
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
        // The other way round: m.db, copied first, is held, and export.pdb,
        // not copied yet, is changed by the other program during that
        // wait. Noted only as it was copied, export.pdb would go into the
        // undo copy as the other program left it and the save would write
        // over that without a word: the save notes every file before the
        // first copy, and stops.
        const Stick stick("changed_before_its_copy");
        std::atomic<int> asked{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(stick.db)) {
                return false;
            }
            if (++asked == 2) {
                write(stick.pdb, "theirs");
            }
            return asked < 4;
        };
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(stick.db) && asked < 4;
        };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(result.error.contains("export.pdb was changed by another program"),
              "changed before its copy while the undo copy waited, the save stops: " + result.error.toStdString());
        check(!ran && read(stick.pdb) == "theirs" && read(stick.db) == stick.dbBefore, "with nothing written");
    }
    {
        // The same, and the other program's export.pdb is as long as the
        // one it replaced and carries its time, as a rewrite within FAT's
        // two-second step can: written just now, its head was noted before
        // the first copy, and the change is still seen.
        const Stick stick("changed_same_size_and_time");
        const auto pdbTime = fs::last_write_time(stick.pdb);
        const std::string pdbWas = read(stick.pdb);
        std::string theirs = pdbWas;
        std::reverse(theirs.begin(), theirs.end());
        std::atomic<int> asked{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(stick.db)) {
                return false;
            }
            if (++asked == 2) {
                write(stick.pdb, theirs);
                fs::last_write_time(stick.pdb, pdbTime);
            }
            return asked < 4;
        };
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(stick.db) && asked < 4;
        };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(theirs != pdbWas && theirs.size() == pdbWas.size(), "the precondition: another export.pdb of the same size");
        check(result.error.contains("export.pdb was changed by another program"),
              "changed with the same size and time while the undo copy waited, the save stops: "
                  + result.error.toStdString());
        check(!ran && read(stick.pdb) == theirs, "with nothing written");
    }
    // And past its first bytes in the same step, as a commit in WAL mode
    // leaves the size, the time and the header (#492): seen all the same.
    // Of m.db, copied already, and of export.pdb, not copied yet.
    for (const bool copiedAlready : {true, false}) {
        const std::string what = copiedAlready ? "copied" : "not copied";
        const Stick stick(copiedAlready ? "one_step_copied" : "one_step_not_copied");
        const fs::path &held = copiedAlready ? stick.pdb : stick.db;
        const fs::path &theirs = copiedAlready ? stick.db : stick.pdb;
        write(stick.pdb, std::string(5000, 'p'));
        std::string changed = read(theirs);
        check(changed.size() > 200, "the precondition: a file longer than its first bytes");
        changed.back() = '!';
        const testing::OneTimeStep step(1s);
        std::atomic<int> asked{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(held)) {
                return false;
            }
            if (++asked == 2) {
                write(theirs, changed);
            }
            return asked < 4;
        };
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(held) && asked < 4;
        };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(result.error.contains("was changed by another program"),
              what + ", changed in the same step while the undo copy waited, the save stops: " + result.error.toStdString());
        check(!ran && read(theirs) == changed, what + ": with nothing written");
    }
    {
        // Held with no sharing at the first look, so its content was not
        // read then, and its time may hide a write: once let go nothing
        // tells, unless the caller knows the content (#543). From there on a
        // write in the same step is seen.
        const Stick stick("one_step_held_first");
        const testing::OneTimeStep step(1s);
        using infrastructure::ContentStamp;
        const auto now = [&] { return infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100); };
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return path == pathToUtf8(stick.db); };
        infrastructure::fileIsUnreadableForTesting() = infrastructure::fileIsOpenForTesting();
        ContentStamp stamp = ContentStamp::of(stick.db);
        check(stamp.wasHeld() && !stamp.whole(), "the precondition: held, so not read");
        check(stamp.contentSince(stick.db, now()) == ContentStamp::Since::Held, "still held: to ask again, not said to be changed");
        letGo();
        ContentStamp unknown = stamp;
        ContentStamp other = stamp;
        ContentStamp nothing = stamp;
        check(unknown.contentSince(stick.db, now()) == ContentStamp::Since::CannotTell && unknown.mayBeWritten()
                  && unknown.contentSince(stick.db, now()) == ContentStamp::Since::CannotTell,
              "let go: nothing tells, and that stays so");
        check(other.contentSince(stick.db, now(), [](const std::string &) { return false; }) == ContentStamp::Since::CannotTell
                  && other.mayBeWritten(),
              "let go, and not what the caller knows: the same answer");
        check(nothing.contentSince(stick.db, now(), [](const std::string &) { return std::nullopt; }) == ContentStamp::Since::Same,
              "let go, and the caller knows of nothing: taken as it is");
        const std::string whole = infrastructure::undoWholeHashOfFile(stick.db).value_or("");
        check(stamp.contentSince(stick.db, now(), [&](const std::string &its) { return its == whole; }) == ContentStamp::Since::Same
                  && !stamp.mayBeWritten(),
              "let go, and what the caller knows: the same");
        write(stick.db, stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!");
        check(stamp.contentSince(stick.db, now()) == ContentStamp::Since::Changed, "written after that: seen");
    }
    {
        // A read that outlasts the step, with a write while it runs.
        const Stick stick("step_ends_in_the_read");
        const testing::OneTimeStep step(0s);
        using infrastructure::ContentStamp;
        ContentStamp stamp = ContentStamp::of(stick.db);
        const std::string theirs = stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!";
        auto &clock = infrastructure::fileTimeHooksForTesting().clock;
        int asked = 0;
        clock = [&, was = clock()] {
            if (++asked == 2) {
                write(stick.db, theirs);
            }
            return was + (asked < 2 ? 0s : 10s);
        };
        const auto since = stamp.contentSince(stick.db, infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100));
        check(since == ContentStamp::Since::Changed && read(stick.db) == theirs, "written during a read that outlasts the step: seen");
    }
    {
        // Nobody writes: the same wait in one step ends in a save.
        const Stick stick("one_step_nobody_writes");
        const testing::OneTimeStep step(1s);
        std::atomic<int> asked{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(stick.pdb) && ++asked < 4;
        };
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            return path == pathToUtf8(stick.pdb) && asked < 4;
        };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        letGo();
        check(result.error.isEmpty() && ran, "held and not written, in one step: saved: " + result.error.toStdString());
    }
    // #520: on FAT and exFAT under Windows a program that writes its library
    // while it keeps it open leaves the time as it was, an old one, until it
    // lets go. While Windows says another program has the file, its time
    // does not count: its content does, and the answer is to ask again.
    {
        using infrastructure::ContentStamp;
        using Since = ContentStamp::Since;
        enum class They { Write, StayIdle, ComeAfterTheLook };
        for (const They they : {They::Write, They::StayIdle, They::ComeAfterTheLook}) {
            const std::string what = they == They::Write      ? "held and written, the time unmoved"
                                     : they == They::StayIdle ? "held, nothing written"
                                                              : "opened after the look";
            const Stick stick("held_time_stays");
            const TimeStays stays;
            NamedHolder engineDj(stick.db, "Engine DJ", they != They::ComeAfterTheLook);
            const auto now = [&] { return infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100); };
            ContentStamp stamp = ContentStamp::of(stick.db);
            if (they == They::ComeAfterTheLook) {
                check(!stamp.whole(), what + ": the precondition: nobody had it, so its old time counted and nothing was read");
                engineDj.open();
            } else {
                check(stamp.whole().has_value(), what + ": Engine DJ has it, so its content is read at the look");
            }
            if (they == They::Write) {
                write(stick.db, stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!");
            }
            const Since since = stamp.contentSince(stick.db, now());
            check(since == (they == They::Write ? Since::Changed : Since::Held),
                  what + ": " + (they == They::Write ? "Changed, not Same" : "Held, to ask again, not Same"));
            if (they == They::StayIdle) {
                engineDj.close();
                check(stamp.contentSince(stick.db, now()) == Since::Same, what + ": let go of with nothing written, the same");
            }
        }
    }
    // Held at the look, so its time can't be trusted then; written with the
    // time frozen, and let go of before the question. Windows says nobody
    // has it by then, its time counts again and is the old one: only the
    // content read at the look tells of the write. The same where Windows
    // can't say who has it at the look.
    {
        using infrastructure::ContentStamp;
        using Since = ContentStamp::Since;
        for (const bool heldAtTheLook : {true, false}) {
            for (const bool toldAtTheQuestion : {true, false}) {
                // Asked once before the write as well, while it was still held:
                // a wait asks again and again.
                for (const bool askedBefore : {false, true}) {
                    const std::string what = std::string(heldAtTheLook ? "Engine DJ had it at the look" : "nobody could tell at the look")
                                             + (askedBefore ? ", asked while it still had it" : "")
                                             + ", written with the time frozen, "
                                             + (toldAtTheQuestion ? "nobody has it at the question" : "nobody can tell at the question");
                    const Stick stick("held_written_let_go");
                    const TimeStays stays;
                    NamedHolder engineDj(stick.db, "Engine DJ", heldAtTheLook);
                    engineDj.cannotTell(!heldAtTheLook);
                    ContentStamp stamp = ContentStamp::of(stick.db);
                    check(stamp.whole().has_value(), what + ": its content is read at the look");
                    if (askedBefore) {
                        const Since then = stamp.contentSince(stick.db, infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100));
                        check(then == (heldAtTheLook ? Since::Held : Since::Same),
                              what + ": before the write, " + (heldAtTheLook ? "Held" : "Same") + ": " + std::to_string(static_cast<int>(then)));
                    }
                    write(stick.db, stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!");
                    engineDj.close();
                    engineDj.cannotTell(!toldAtTheQuestion);
                    const auto now = infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100);
                    const Since since = stamp.contentSince(stick.db, now);
                    check(since == Since::Changed, what + ": Changed, never Same: " + std::to_string(static_cast<int>(since)));
                }
            }
        }
    }
    {
        // Engine DJ has m.db open and does nothing: the commit of the scratch
        // copy waits, then the save goes back whole and names Engine DJ.
        const Stick stick("held_idle_named");
        const TimeStays stays;
        const NamedHolder engineDj(stick.db, "Engine DJ");
        const SaveLoopResult result = largeSave(stick);
        check(result.error.contains("Engine DJ has it open") && !result.error.contains("another program"),
              "Engine DJ holds m.db and writes nothing: the save is refused and names it: " + result.error.toStdString());
        check(result.rolledBack && stick.before(), "and goes back whole");
    }
    {
        // A virus scanner has m.db for a moment as the scratch copy is to go
        // in: the save waits, carries on, and leaves no word of it.
        const Stick stick("held_by_a_scanner");
        const TimeStays stays;
        NamedHolder scanner(stick.db, "MsMpEng", false);
        const SaveLoopResult result = largeSave(stick, [&] {
            scanner.open();
            scanner.letsGoAfter(700ms);
        });
        const QString notes = result.notes.join(QLatin1Char(' '));
        check(result.error.isEmpty() && read(stick.db) == "db after" && read(stick.pdb) == "pdb after",
              "a scanner that lets go within the wait: saved: " + result.error.toStdString());
        check(!notes.contains("MsMpEng") && !notes.contains("another program") && infrastructure::lastReplaceNote().empty(),
              "and nothing is said of it: " + notes.toStdString());
    }
    {
        // Engine DJ lets go without a write, and on FAT that moves the time
        // (#521): the same bytes with another time are no change, and the
        // save goes through.
        const Stick stick("held_then_time_moves");
        TimeStays stays;
        NamedHolder engineDj(stick.db, "Engine DJ");
        const SaveLoopResult result = largeSave(stick, [&] { engineDj.letsGoAfter(700ms, [&] { stays.moves(); }); });
        check(result.error.isEmpty() && read(stick.db) == "db after",
              "held, then let go of with nothing written and a moved time: saved: " + result.error.toStdString());
    }
    // #577: that program lets go between two of Seabass's questions, the look
    // at the time and who has the file open. The look found the old time and
    // the answer is nobody, so the time has to be looked at again.
    using When = LetsGoBetween::When;
    const auto oneByteOther = [](const Stick &stick) { return stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!"; };
    const auto at = [](When when, int nth) {
        return std::string(when == When::AfterALook ? "let go after look " : "let go before question ") + std::to_string(nth);
    };
    {
        // The three that ask, each by itself: the stamp, the undo's watch
        // and the put-back of a database.
        using infrastructure::ContentStamp;
        using infrastructure::MayReplace;
#if defined(__linux__)
        {
            // It can't be looked at any more once nobody has it: that is not
            // said to be a change (#577).
            const Stick stick("let_go_and_not_looked_at");
            fs::last_write_time(stick.db, fs::file_time_type::clock::now() - 1h);
            ContentStamp stamp = ContentStamp::of(stick.db);
            const auto now = infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100);
            infrastructure::whoHasOpenForTesting() = [&](const std::string &) {
                fs::remove(stick.db);
                fs::create_symlink("m.db", stick.db);  // to itself
                return infrastructure::FileHolders{infrastructure::FileHolders::Answer::Nobody, {}};
            };
            const auto since = stamp.contentSince(stick.db, now);
            infrastructure::whoHasOpenForTesting() = nullptr;
            check(!infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100).looked, "the precondition: it can't be looked at");
            check(since == ContentStamp::Since::CannotTell, "not looked at once nobody has it: can't tell, not Changed");
        }
#endif
        // Another program has it with no sharing at the first look, and lets
        // go without a write. What it holds is nothing the caller knows. It
        // may have been written before that only where its time is of this
        // step: an old one would show it, and a failed save puts it back (#543).
        for (const bool old : {true, false}) {
            const Stick stick("held_at_the_first_look");
            // FAT keeps whole seconds: only such a time may hide a write.
            const fs::file_time_type time = std::chrono::floor<std::chrono::seconds>(fs::file_time_type::clock::now()) - (old ? 1h : 0h);
            infrastructure::fileTimeHooksForTesting() = {[&](const fs::path &path, fs::file_time_type real) {
                return path == stick.db ? time : real;
            }, {}};
            bool open = true;
            const auto has = [&](const std::string &path) { return open && pathFromUtf8(path) == stick.db; };
            infrastructure::whoHasOpenForTesting() = [&](const std::string &path) -> std::optional<infrastructure::FileHolders> {
                using infrastructure::FileHolders;
                return has(path) ? FileHolders{FileHolders::Answer::Others, {{4242, "MsMpEng"}}} : FileHolders{FileHolders::Answer::Nobody, {}};
            };
            infrastructure::fileIsUnreadableForTesting() = has;
            ContentStamp stamp = ContentStamp::of(stick.db);
            const bool wasHeld = stamp.wasHeld();
            open = false;
            const auto notKnown = [](const std::string &) { return std::optional<bool>(false); };
            const auto since = stamp.contentSince(stick.db, infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100), notKnown);
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::whoHasOpenForTesting() = nullptr;
            infrastructure::fileTimeHooksForTesting() = {};
            const std::string what = std::string("held at the first look, its time ") + (old ? "an hour old" : "of this step");
            check(wasHeld, what + ": the precondition: it was held, and not read");
            check(stamp.mayBeWritten() == !old && since == (old ? ContentStamp::Since::Same : ContentStamp::Since::CannotTell),
                  what + (old ? ": not in doubt" : ": in doubt"));
        }
        // The same for a database a failed save puts back: what it holds once
        // it is let go of is put over only where the caller knows it (#543).
        for (const bool known : {true, false}) {
            const Stick stick("held_as_it_is_put_back");
            const fs::file_time_type time = std::chrono::floor<std::chrono::seconds>(fs::file_time_type::clock::now());
            infrastructure::fileTimeHooksForTesting() = {[&](const fs::path &path, fs::file_time_type real) {
                return path == stick.db ? time : real;
            }, {}};
            bool open = true;
            const auto has = [&](const std::string &path) { return open && pathFromUtf8(path) == stick.db; };
            infrastructure::whoHasOpenForTesting() = [&](const std::string &path) -> std::optional<infrastructure::FileHolders> {
                using infrastructure::FileHolders;
                return has(path) ? FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}} : FileHolders{FileHolders::Answer::Nobody, {}};
            };
            infrastructure::fileIsUnreadableForTesting() = has;
            infrastructure::DatabasePutBack back;
            back.target = stick.db;
            back.stickGone = [] { return false; };
            int asked = 0;
            back.known = [&](const std::string &) {
                ++asked;
                return std::optional<bool>(known);
            };
            // Asked right after the first look, which found it held.
            back.asLastSeen = [&](std::string &) {
                open = false;
                return true;
            };
            std::string failure;
            std::function<MayReplace()> stillSame;
            const auto prepared = infrastructure::settleForPutBack(back, failure, stillSame);
            const MayReplace may = stillSame();
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::whoHasOpenForTesting() = nullptr;
            infrastructure::fileTimeHooksForTesting() = {};
            const std::string what = std::string("held as it is to be put back, what it holds ") + (known ? "known" : "not known");
            check(prepared == infrastructure::PutBackPrepared::Ready && !open, what + ": the precondition: let go of after the first look");
            check(may == (known ? MayReplace::Yes : MayReplace::CannotTell), what + (known ? ": it is put back" : ": nothing is put over it"));
            check(asked > 0, what + ": the caller was asked");
        }
        for (const When when : {When::AfterALook, When::BeforeAQuestion}) {
            const Stick stick("let_go_between_stamp");
            const std::string theirs = oneByteOther(stick);
            const auto now = [&] { return infrastructure::StickDatabaseStamp::fileStamp(stick.db, 100); };
            {
                LetsGoBetween engineDj(stick.db, when, 1, theirs);
                ContentStamp stamp = ContentStamp::of(stick.db);
                check(!stamp.whole(), at(when, 1) + ", the stamp: the precondition: its time counted, nothing was read");
                engineDj.open();
                const auto since = stamp.contentSince(stick.db, now());
                check(engineDj.letGo() && since == ContentStamp::Since::Changed, at(when, 1) + ", the stamp: Changed, not Same");
            }
            {
                // Its time is ahead of the clock and was seen to tell (#517).
                write(stick.db, stick.dbBefore);
                LetsGoBetween engineDj(stick.db, when, 1, theirs, -1h);
                ContentStamp stamp = ContentStamp::of(stick.db);
                stamp.goByTimesAhead({{application::normalizedPathKey(pathToUtf8(stick.db)), engineDj.time()}}, stick.db);
                engineDj.open();
                const auto since = stamp.contentSince(stick.db, now());
                check(engineDj.letGo() && since == ContentStamp::Since::Changed, at(when, 1) + ", a time ahead: Changed, not Same");
            }
            {
                write(stick.db, stick.dbBefore);
                LetsGoBetween engineDj(stick.db, when, 1, theirs);
                infrastructure::LibraryWatch watch([] { return false; });
                watch.look(pathToUtf8(stick.db));
                engineDj.open();
                std::string why;
                const MayReplace may = watch.mayReplace(pathToUtf8(stick.db), why);
                check(engineDj.letGo() && may == MayReplace::Changed, at(when, 1) + ", the undo's watch: Changed, not Yes");
            }
            {
                write(stick.db, stick.dbBefore);
                LetsGoBetween engineDj(stick.db, when, 1, theirs);
                infrastructure::DatabasePutBack back;
                back.target = stick.db;
                back.stickGone = [] { return false; };
                std::string failure;
                std::function<MayReplace()> stillSame;
                const auto prepared = infrastructure::settleForPutBack(back, failure, stillSame);
                engineDj.open();
                const MayReplace may = stillSame();
                check(prepared == infrastructure::PutBackPrepared::Ready && engineDj.letGo() && may == MayReplace::Changed,
                      at(when, 1) + ", the put-back: Changed, not Yes");
            }
        }
    }
    // The undo's watch over a song (#585): whether it is open is asked before
    // the look at its time, so what was written as it was let go of shows.
    for (const When when : {When::AfterALook, When::BeforeAQuestion}) {
        const Stick stick("let_go_between_song");
        const fs::path song = stick.root / "Contents" / "Song.mp3";
        fs::create_directories(song.parent_path());
        write(song, "as it was");
        LetsGoBetween other(song, when, 1, "theirs !!");
        infrastructure::LibraryWatch watch([] { return false; });
        watch.look(pathToUtf8(song));
        other.open();
        std::string why;
        const auto may = watch.mayReplace(pathToUtf8(song), why);
        check(other.letGo() && read(song) == "theirs !!" && may != infrastructure::MayReplace::Yes,
              at(when, 1) + ", the undo's watch over a song: not replaced");
    }
    {
        // A library is never opened shared with nobody for it: Engine DJ
        // could open it read-only in that instant (#520).
        const Stick stick("watched_library");
        fs::last_write_time(stick.db, fs::file_time_type::clock::now() - 1h);
        const std::uint64_t before = infrastructure::opensWithoutSharing();
        infrastructure::LibraryWatch watch([] { return false; });
        watch.look(pathToUtf8(stick.db));
        std::string why;
        const auto may = watch.mayReplace(pathToUtf8(stick.db), why);
        check(may == infrastructure::MayReplace::Yes && infrastructure::opensWithoutSharing() == before,
              "the undo's watch over a library: asked without an open shared with nobody " + why);
    }
    {
        // A write that waits and has only the size and time to go by: a
        // library file, and one that is none.
        for (const char *name : {"m.db", "cover.jpg"}) {
            for (const When when : {When::AfterALook, When::BeforeAQuestion}) {
                for (int nth = 2; nth <= 6; ++nth) {
                    const Stick stick("let_go_between_write");
                    const fs::path file = stick.db.parent_path() / name;
                    write(file, "as it was");
                    LetsGoBetween engineDj(file, when, nth, "theirs !!");
                    engineDj.open(true);
                    const bool written = infrastructure::writeFileDurablyAtomic(pathToUtf8(file), "ours");
                    check(engineDj.letGo() && !written && read(file) == "theirs !!" && infrastructure::lastReplaceFoundFileChanged(),
                          at(when, nth) + ", a write of " + name + " that waits: theirs stays");
                }
            }
        }
        // Let go of with nothing written and no time moved: it goes through.
        const Stick stick("let_go_between_nothing");
        OpenElsewhere open(stick.db, 300ms);
        check(infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "ours") && read(stick.db) == "ours",
              "let go of with nothing written: the write that waited goes through");
    }
    {
        // Windows can't say who has it, and the question a person waits for
        // found it held once: that answer stays after it was let go of, and
        // keeps no write from being tried.
        const Stick stick("let_go_between_question");
        std::atomic<bool> held{true};
        infrastructure::whoHasOpenForTesting() = [&](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            return path == pathToUtf8(stick.db)
                ? std::optional(infrastructure::FileHolders{infrastructure::FileHolders::Answer::CannotTell, {}})
                : std::nullopt;
        };
        infrastructure::openWithoutSharingForTesting() = [&](const std::string &) -> std::optional<bool> { return held.load(); };
        std::atomic<int> refused{0};
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            held = held && !(path == pathToUtf8(stick.db) && ++refused > 3);
            return held && path == pathToUtf8(stick.db);
        };
        {
            const infrastructure::HeldOpenQuestion question;
            check(infrastructure::fileIsHeldOpenForAPerson(pathToUtf8(stick.db)), "a held library nobody can tell about: held");
            check(infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "ours") && read(stick.db) == "ours" && !held,
                  "and written once it is let go of: " + infrastructure::lastReplaceNote());
        }
        infrastructure::whoHasOpenForTesting() = nullptr;
        infrastructure::openWithoutSharingForTesting() = nullptr;
        infrastructure::fileIsOpenForTesting() = nullptr;
    }
    // The undo copy waits for export.pdb, and m.db is let go of meanwhile
    // with nothing written: only its time moved. A small save has read
    // nothing of m.db that would tell that from a write, so it may stop; it
    // has written nothing then. Not every look or question comes. It does not
    // always stop: at least one save that saw the time move goes through.
    int savedAfterLettingGo = 0;
    for (const When when : {When::AfterALook, When::BeforeAQuestion}) {
        for (int nth = 1; nth <= 3; ++nth) {
            const Stick stick("let_go_between_undo_copy");
            LetsGoBetween engineDj(stick.db, when, nth, {});
            std::atomic<int> asked{0};
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                if (path != pathToUtf8(stick.pdb)) {
                    return false;
                }
                if (++asked == 2) {
                    engineDj.open();
                }
                return asked < 4;
            };
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
                return path == pathToUtf8(stick.pdb) && asked < 4;
            };
            bool ran = false;
            const SaveLoopResult result = stick.save(writesBoth(stick, ran));
            letGo();
            const std::string what = at(when, nth) + ", noted before the undo copy waited, nothing written: ";
            check(nth > 1 || engineDj.letGo(), what + "it let go");
            check(result.error.isEmpty() ? ran && read(stick.db) == "after"
                                         : engineDj.letGo() && !ran && stick.before() && result.error.contains("m.db was changed by another program"),
                  what + "saved, or stopped with nothing written: " + result.error.toStdString());
            savedAfterLettingGo += engineDj.letGo() && result.error.isEmpty() ? 1 : 0;
        }
    }
    check(savedAfterLettingGo > 0, "noted before the undo copy waited, nothing written: at least one is saved");
    // Through a save: the commit of a scratch copy, and the write of a
    // change. Let go of without a write the time moves as well, and that is
    // no change (#521): the save goes through.
    for (const bool writes : {true, false}) {
        for (const bool scratch : {true, false}) {
            for (const When when : {When::AfterALook, When::BeforeAQuestion}) {
                for (int nth = 1; nth <= 6; ++nth) {
                    if (!scratch && !writes) {
                        continue;  // a write with only the time to go by refuses
                    }
                    if (!scratch && when == When::AfterALook && nth == 1) {
                        // Right after the only look before the first try,
                        // with no wait: nothing can tell.
                        continue;
                    }
                    const Stick stick("let_go_between_save");
                    const std::string theirs = oneByteOther(stick);
                    LetsGoBetween engineDj(stick.db, when, nth, writes ? theirs : std::string());
                    const SaveLoopResult result = scratch
                        ? largeSave(stick, [&] { engineDj.open(true); })
                        : stick.save({std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &) {
                              engineDj.open(true);
                              return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.db), "db after")
                                  ? ChangeOutcome::success()
                                  : ChangeOutcome::failure("m.db not written" + QString::fromStdString(infrastructure::lastReplaceNote()));
                          })});
                    const std::string what = at(when, nth) + (scratch ? ", a scratch copy to go in" : ", a change that writes")
                                             + (writes ? ", written" : ", nothing written") + ": ";
                    check(engineDj.letGo(), what + "it let go");
                    if (writes) {
                        check(read(stick.db) == theirs && !result.error.isEmpty(), what + "theirs stays: " + result.error.toStdString());
                    } else {
                        check(read(stick.db) == "db after" && result.error.isEmpty(), what + "saved: " + result.error.toStdString());
                    }
                }
            }
        }
    }
    // A removal waits as a replace does. A file the save created, which
    // another program opened after Seabass's look at it and wrote before it
    // let go, stays: by Undo, and by the rollback of a save that failed.
    for (const bool undoes : {true, false}) {
        for (const char *name : {"new.db", "new.db-wal", "ANLZ0000.DAT", "Song.mp3"}) {
            const bool library = infrastructure::isLibraryFile(name);
            const bool song = std::string_view(name).ends_with(".mp3");
            int hit = 0;
            for (int nth = 1; nth <= 6; ++nth) {
                for (const int tries : {0, 1, 3}) {
                    const Stick stick("removal_waits");
                    const fs::path file = library ? stick.db.parent_path() / name
                                          : song  ? stick.root / "Contents" / name
                                                  : stick.root / "PIONEER" / "USBANLZ" / "P001" / "00000001" / name;
                    fs::create_directories(file.parent_path());
                    const std::string theirs = "theirs, as long as it";
                    const std::string ours = "ours, just as long !!";
                    OpensBeforeATry other(file, nth, tries, theirs);
                    class Creates : public ScriptedChange
                    {
                    public:
                        Creates(const fs::path &created, std::function<ChangeOutcome(SaveContext &)> run)
                            : ScriptedChange("creates", "engine", pathToUtf8(created), std::move(run)), m_created(created)
                        {
                        }
                        std::vector<BackupTarget> filesToBackup(SaveContext &) const override
                        {
                            BackupTarget target{pathToUtf8(m_created), "open-file-test"};
                            target.removeOnRestoreIfAbsent = true;
                            target.onlyWhereFree = m_created.extension() == ".mp3";
                            return {target};
                        }

                    private:
                        fs::path m_created;
                    };
                    const auto creates = std::make_shared<Creates>(file, [&](SaveContext &ctx) {
                        write(file, ours);
                        if (song) {
                            ctx.noteWrittenFile(pathToUtf8(file), infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(ours)), {});
                        }
                        if (!undoes) {
                            other.arm();
                            return ChangeOutcome::failure("refused on purpose");
                        }
                        return ChangeOutcome::success();
                    });
                    const SaveLoopResult saved = undoes && song ? stick.save(stick.withLibraries(creates)) : stick.save({creates});
                    const std::string what = std::string(undoes ? "undo" : "rollback") + " removes " + name + ", opened before try "
                                             + std::to_string(nth) + ", for " + std::to_string(tries) + " more: ";
                    SaveLoopResult result = saved;
                    if (undoes) {
                        check(saved.error.isEmpty() && !saved.backups.empty(), what + "saved: " + saved.error.toStdString());
                        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
                            if (pathFromUtf8(target).filename() == file.filename()) {
                                other.arm();
                            }
                        });
                        result = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
                        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
                    }
                    if (other.letGo()) {
                        ++hit;
                        check(fs::exists(file) && read(file) == theirs && !result.error.isEmpty(),
                              what + "theirs stays: " + result.error.toStdString());
                        if (undoes && library) {
                            check(result.error.count("another program changed") == 1, what + "said once: " + result.error.toStdString());
                        }
                    } else {
                        check(!fs::exists(file), what + "removed before that: " + result.error.toStdString());
                    }
                }
            }
            check(hit > 0,
                  std::string(undoes ? "undo" : "rollback") + " of " + name + ": the other program came in between in " + std::to_string(hit));
        }
    }
    // Between the undo's look at a file the save created and the removal
    // Seabass's own player is asked to let go of it, which can take a while:
    // what another program writes then stays (#585).
    for (const char *name : {"ANLZ0000.DAT", "Song.mp3"}) {
        for (const int nth : {1, 2}) {
            const Stick stick("written_as_the_player_lets_go");
            const fs::path file = (std::string_view(name).ends_with(".mp3") ? stick.root / "Contents"
                                                                             : stick.root / "PIONEER" / "USBANLZ" / "P001" / "00000001") / name;
            fs::create_directories(file.parent_path());
            const std::string what = std::string("undo removes ") + name + ", written as the player lets go, time " + std::to_string(nth) + ": ";
            const auto writes = std::make_shared<ScriptedChange>("writes", "engine", pathToUtf8(file), [&](SaveContext &) {
                write(file, "ours, as long");
                return ChangeOutcome::success();
            });
            const bool song = std::string_view(name).ends_with(".mp3");
            const SaveLoopResult saved = song ? stick.save(stick.withLibraries(writes)) : stick.save({writes});
            check(saved.error.isEmpty() && !saved.backups.empty(), what + "saved: " + saved.error.toStdString());
            fs::last_write_time(file, fs::file_time_type::clock::now() - 1h);
            bool removing = false;
            int asked = 0;
            infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
                removing = removing || pathFromUtf8(target) == file;
            });
            infrastructure::letGoOfFile() = [&](const std::string &path) {
                if (removing && pathFromUtf8(path) == file && ++asked == nth) {
                    write(file, "theirs, saved");
                }
            };
            const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            infrastructure::letGoOfFile() = nullptr;
            infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
            check(asked >= nth, what + "the precondition: asked " + std::to_string(asked) + " times");
            check(fs::exists(file) && read(file) == "theirs, saved" && undone.error.contains(QStringLiteral("another program changed")),
                  what + "theirs stays: " + undone.error.toStdString());
        }
    }
    // Another program keeps a file that is no library open for all of the
    // wait: the undo puts nothing there, says so, and is offered again (#585).
    for (const char *name : {"ANLZ0000.DAT", "Song.mp3"}) {
        for (const bool removes : {true, false}) {
            const Stick stick("held_all_along");
            const fs::path file = (std::string_view(name).ends_with(".mp3") ? stick.root / "Contents"
                                                                             : stick.root / "PIONEER" / "USBANLZ" / "P001" / "00000001") / name;
            fs::create_directories(file.parent_path());
            if (!removes) {
                write(file, "before");
            }
            const std::string what = std::string("undo ") + (removes ? "removes " : "puts back ") + name + ", open all along: ";
            const auto writes = std::make_shared<ScriptedChange>("writes", "engine", pathToUtf8(file), [&](SaveContext &) {
                write(file, "after!");
                return ChangeOutcome::success();
            });
            const bool newSong = removes && std::string_view(name).ends_with(".mp3");
            const SaveLoopResult saved = newSong ? stick.save(stick.withLibraries(writes)) : stick.save({writes});
            check(saved.error.isEmpty() && !saved.backups.empty(), what + "saved: " + saved.error.toStdString());
            int asked = 0;
            bool undoing = false;
            const auto hasIt = [&](const std::string &path) {
                const bool its = undoing && pathFromUtf8(path) == file;
                asked += its ? 1 : 0;
                return its;
            };
            infrastructure::openWithoutSharingForTesting() = [&](const std::string &path) -> std::optional<bool> {
                return pathFromUtf8(path) == file ? std::optional(hasIt(path)) : std::nullopt;
            };
            infrastructure::fileIsOpenForTesting() = hasIt;
            undoing = true;
            const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            undoing = false;
            infrastructure::openWithoutSharingForTesting() = nullptr;
            infrastructure::fileIsOpenForTesting() = nullptr;
            const QString named = QString::fromUtf8(std::string_view(name).ends_with(".mp3") ? "Song.mp3" : "rekordbox library");
            check(asked > 0 && fs::exists(file) && read(file) == "after!", what + "it stays as it is: " + undone.error.toStdString());
            check(undone.error.contains(named) && undone.error.contains(QStringLiteral("another program has it open")),
                  what + "said, with the file: " + undone.error.toStdString());
            check(undone.error.contains(QStringLiteral("Undo Last Save again")), what + "and to try again: " + undone.error.toStdString());
            const SaveLoopResult again = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            check(again.error.isEmpty() && (removes ? !fs::exists(file) : read(file) == "before"),
                  what + "once it is let go of, the undo goes through: " + again.error.toStdString());
        }
    }
    // Whether another program has it open can't be told: that is not nobody.
    // But a damaged file goes, by the list damageReading() has too (#295).
    for (const std::uint32_t error : {5u /* ERROR_ACCESS_DENIED */, 23u, 27u, 30u, 1117u, 1392u, 1393u}) {
        const bool damaged = error != 5;
        check(infrastructure::isDamageError(error) == damaged, "damage or not: Windows error " + std::to_string(error));
        for (const bool removes : {true, false}) {
            const Stick stick("open_or_not_untold");
            const fs::path song = stick.root / "Contents" / "Song.mp3";
            fs::create_directories(song.parent_path());
            if (!removes) {
                write(song, "before");
            }
            const std::string what = std::string("undo ") + (removes ? "removes" : "puts back")
                                     + " a song whose open alone fails with " + std::to_string(error) + ": ";
            const auto writes = std::make_shared<ScriptedChange>("writes", "engine", pathToUtf8(song), [&](SaveContext &) {
                write(song, "after!");
                return ChangeOutcome::success();
            });
            const SaveLoopResult saved = removes ? stick.save(stick.withLibraries(writes)) : stick.save({writes});
            check(saved.error.isEmpty() && !saved.backups.empty(), what + "saved: " + saved.error.toStdString());
            infrastructure::openWithoutSharingErrorForTesting() = [&](const std::string &path) {
                return pathFromUtf8(path) == song ? error : 0u;
            };
            const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            infrastructure::openWithoutSharingErrorForTesting() = nullptr;
            if (damaged) {
                check(undone.error.isEmpty() && (removes ? !fs::exists(song) : read(song) == "before"),
                      what + "a damaged one goes: " + undone.error.toStdString());
                continue;
            }
            check(fs::exists(song) && read(song) == "after!" && undone.error.contains("Song.mp3"),
                  what + "it stays, and is named: " + undone.error.toStdString());
            const SaveLoopResult again = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            check(again.error.isEmpty() && (removes ? !fs::exists(song) : read(song) == "before"),
                  what + "once it can be told, the undo goes through: " + again.error.toStdString());
        }
    }
    for (const char *name : {"new.db", "new.db-wal", "Song.mp3"}) {
        // One the stick refuses to remove is not told as one to put back.
        const Stick stick("removal_refused");
        const bool library = infrastructure::isLibraryFile(name);
        const fs::path file = library ? stick.db.parent_path() / name : stick.root / "Contents" / name;
        fs::create_directories(file.parent_path());
        const auto creates = std::make_shared<ScriptedChange>("creates", "engine", pathToUtf8(file), [&](SaveContext &) {
            write(file, "ours");
            return ChangeOutcome::success();
        });
        const SaveLoopResult saved = library ? stick.save({creates}) : stick.save(stick.withLibraries(creates));
        check(saved.error.isEmpty() && !saved.backups.empty(), "a removal refused: saved: " + saved.error.toStdString());
        bool reached = false;
        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
            if (pathFromUtf8(target).filename() == file.filename()) {
                reached = true;
                infrastructure::doubtAboutNameForTesting = [&](const fs::path &asked) {
                    return asked.filename() == file.filename() ? std::make_error_code(std::errc::read_only_file_system) : std::error_code();
                };
            }
        });
        const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
        infrastructure::doubtAboutNameForTesting = nullptr;
        check(reached, std::string("the undo comes as far as removing ") + name + ": " + undone.error.toStdString());
        const QString reason = QString::fromStdString(std::make_error_code(std::errc::read_only_file_system).message());
        check(fs::exists(file) && !undone.error.isEmpty() && !undone.error.contains("could not be put back")
                  && !undone.error.contains("could not be written")
                  && (!library || (undone.error.contains(" could not be removed: ") && undone.error.contains(reason))),
              std::string("a removal of ") + name + " refused: told: " + undone.error.toStdString());
        if (std::string_view(name).ends_with("-wal")) {
            check(undone.error.contains("a change log beside the Engine library could not be removed: "),
                  "a log that stays is not told as the library: " + undone.error.toStdString());
        }
    }
    {
        // Let go of with nothing written: removed after the wait.
        const Stick stick("removal_after_a_wait");
        const fs::path song = stick.root / "Contents" / "Song.mp3";
        std::unique_ptr<OpenElsewhere> open;
        const SaveLoopResult result = stick.save({std::make_shared<ScriptedChange>("creates", "engine", pathToUtf8(song), [&](SaveContext &) {
            write(song, "ours");
            open = std::make_unique<OpenElsewhere>(song, 300ms);
            return ChangeOutcome::failure("refused on purpose");
        })});
        check(result.rolledBack && !fs::exists(song), "held and let go of with nothing written: removed: " + result.error.toStdString());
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
        // Each held attempt began the archive entry again: the copy that
        // went through must be the only export.pdb the undo record lists,
        // and it holds the file as it was (#345).
        int pdbEntries = 0;
        std::string stored;
        for (const auto &backup : result.backups) {
            const fs::path archive = pathFromQString(backup.backupDir) / pathFromQString(backup.id) / "backup.zip";
            namespace sb = infrastructure::stick_backup;
            sb::PosixArchiveFile file(archive, sb::PosixArchiveFile::OpenMode::ReadOnly);
            const sb::Zip64Reader reader = sb::Zip64Reader::open(file);
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                if (reader.entries()[i].name.ends_with("/export.pdb")) {
                    ++pdbEntries;
                    stored = reader.readEntryToString(i);
                }
            }
        }
        check(pdbEntries == 1, "the undo record lists export.pdb once, not once per attempt: "
                                   + std::to_string(pdbEntries));
        check(stored == "pdb before", "and holds it as it was: " + stored);
    }
    // Going back never takes another program's work with it: a file it
    // changed while the save waited stays, is named, and the undo records
    // stay for who wants the state before the save.
    const auto recordsOn = [](const Stick &stick) {
        return infrastructure::backup::FilesystemBackupStore(pathToUtf8(stick.root / "Seabass" / "backups")).list().size();
    };
    const auto leftToThem = [&](const Stick &stick, const SaveLoopResult &result, const std::string &name, const std::string &what) {
        const QString error = result.error;
        check(!result.rolledBack && error.contains("another program changed " + QString::fromStdString(name) + " while Seabass waited")
                  && error.contains("The other library files are back")
                  && error.contains("close the other program, then press Discard and Undo Last Save"),
              what + ", it is named: " + error.toStdString());
        check(read(stick.pdb) == "pdb before", "and export.pdb is back");
        check(recordsOn(stick) > 0, "and the undo records stay");
    };
    const auto undoPutsBack = [](const Stick &stick, const SaveLoopResult &result) {
        // A save that says all is back keeps no records: there is nothing to undo.
        check(!result.backups.empty(), "the save keeps its undo records: " + result.error.toStdString());
        if (result.backups.empty()) {
            return;
        }
        const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(result.backups)});
        check(undone.error.isEmpty() && stick.before(), "and Undo puts both libraries back: " + undone.error.toStdString());
    };
    // What a failed undo says: nothing is staged then, and it was no save.
    // And the put-back Carry On does first, where the session says what to
    // press. Another program writes m.db while the undo does, or the second
    // file the undo writes, and all after it, cannot be written.
    for (const bool carryOn : {false, true}) {
        for (const bool theyWrite : {true, false}) {
            const std::string what = std::string(carryOn ? "Carry On's put-back" : "Undo")
                                     + (theyWrite ? " beside another program: " : " that cannot write: ");
            const Stick stick("undo_says");
            bool ran = false;
            const SaveLoopResult saved = stick.save(writesBoth(stick, ran));
            check(saved.error.isEmpty() && ran, what + "saved first: " + saved.error.toStdString());
            const auto undo = std::make_shared<RestoreBackupsChange>(saved.backups);
            if (carryOn) {
                undo->keepWrittenTimes();
            }
            bool wrote = false;
            std::string first;
            bool fails = false;
            infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep step) {
                const bool theDb = pathFromUtf8(path) == pathFromUtf8(pathToUtf8(stick.db) + ".tmp-seabass-write");
                const bool thePdb = pathFromUtf8(path) == pathFromUtf8(pathToUtf8(stick.pdb) + ".tmp-seabass-write");
                if (step != infrastructure::DurableStep::Flush || !(theDb || thePdb)) {
                    return 0;
                }
                if (theyWrite) {
                    if (theDb && !wrote) {
                        wrote = true;
                        write(stick.db, "theirs");
                    }
                    return 0;
                }
                first = first.empty() ? path : first;
                fails = fails || path != first;
                return fails ? EIO : 0;
            });
            const SaveLoopResult undone = stick.save({undo});
            infrastructure::setDurableStepFailureForTests(nullptr);
            const std::string said = undone.error.toStdString();
            check(theyWrite ? wrote && read(stick.db) == "theirs" : fails, what + "it went wrong as meant");
            check(undone.error.contains(theyWrite ? "the Engine library could not be put back: another program changed it while "
                                                    "Seabass waited for it; Seabass left that as it is now. The other"
                                                  : "putting the stick back as it was before this undo failed"),
                  what + said);
            check(undone.error.count("another program changed") == (theyWrite ? 1 : 0)
                      && !undone.error.contains("was kept") && said.starts_with("Undo Last Save stopped: ") == !carryOn,
                  what + "nothing twice, nor what is not so: " + said);
            check(said.find("this save") == std::string::npos && said.find("Discard") == std::string::npos,
                  what + "nothing of a save or of changes to discard: " + said);
            check((said.find("press Undo Last Save again") != std::string::npos) == !carryOn,
                  what + "what to press: " + said);
        }
    }
#if !defined(_WIN32)  // Windows reads again only while the file is held
    {
        // m.db's first read stops partway (a sector that read on the second
        // try), so the undo record holds the bytes of that try as an entry
        // never finished, ahead of the whole one. Undo reads past them.
        Stick stick("read_stopped_once");
        stick.dbBefore = testing::incompressible(6 * 1024 * 1024, 11);
        write(stick.db, stick.dbBefore);
        int asked = 0;
        infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            if (path == pathToUtf8(stick.db) && ++asked == 1) {
                return 5 * 1024 * 1024;
            }
            return std::nullopt;
        };
        bool ran = false;
        const SaveLoopResult result = stick.save(writesBoth(stick, ran));
        infrastructure::readStopsAtForTesting() = nullptr;
        // Asked twice for the undo record, then once for the copy aside.
        check(result.error.isEmpty() && ran && asked == 3,
              "a read that stopped once and worked the next time lets the save go on: " + result.error.toStdString());
        // The precondition: the abandoned bytes are in the archive. What it
        // lists is a little over 6 MiB; the first try left most of 5 more.
        std::uintmax_t archiveBytes = 0;
        for (const auto &backup : result.backups) {
            archiveBytes += fs::file_size(pathFromQString(backup.backupDir) / pathFromQString(backup.id) / "backup.zip");
        }
        check(archiveBytes > 10u * 1024 * 1024,
              "the first try's bytes stay in the archive as dead space: " + std::to_string(archiveBytes));
        undoPutsBack(stick, result);
    }
#endif
    const auto writes = [](const fs::path &file, const std::string &bytes) {
        return infrastructure::writeFileDurablyAtomic(pathToUtf8(file), bytes)
                   ? ChangeOutcome::success()
                   : ChangeOutcome::failure("not written" + QString::fromStdString(infrastructure::lastReplaceNote()));
    };
    const auto change = [](const fs::path &file, std::function<ChangeOutcome(SaveContext &)> run) {
        return std::make_shared<ScriptedChange>(pathToQString(file.filename()), "engine", pathToUtf8(file), std::move(run));
    };
    // In the wait of the change's own write; let go, and given up on.
    for (const auto time : {800ms, 60000ms}) {
        const Stick stick("theirs_in_the_write");
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({
            change(stick.pdb, [&](SaveContext &) { return writes(stick.pdb, "pdb after"); }),
            change(stick.db, [&](SaveContext &) {
                other = std::make_unique<HeldAndChanged>(stick.db, stick.db, time, true);
                return writes(stick.db, "db after");
            }),
        });
        other.reset();
        check(read(stick.db) == "theirs", "changed in the wait of a write, m.db stays theirs");
        leftToThem(stick, result, "the Engine library", time == 800ms ? "let go" : "never let go");
        undoPutsBack(stick, result);
    }
    // #520 through a save: m.db is noted while Engine DJ has it (or while
    // Windows can't say who has it), so the change's own write waits; in
    // that wait Engine DJ writes it with the time frozen and lets go, and the
    // question after the wait finds nobody has it. The write is refused and
    // m.db stays theirs. (A write by another program with no wait at all
    // goes unseen by design, with or without a moved time: Seabass compares
    // what it noted only after it waited for an open file.)
    for (const bool cannotTell : {false, true}) {
        const std::string what = cannotTell ? "m.db written with its time frozen where Windows can't say who has it"
                                            : "m.db written by Engine DJ with its time frozen, let go of in the write's wait";
        const Stick stick("held_written_let_go_save");
        const std::string theirs = stick.dbBefore.substr(0, stick.dbBefore.size() - 1) + "!";
        const TimeStays stays;
        NamedHolder engineDj(stick.db, "Engine DJ");
        engineDj.cannotTell(cannotTell);
        engineDj.refusesReplace();
        const SaveLoopResult result = stick.save({
            change(stick.pdb, [&](SaveContext &) { return writes(stick.pdb, "pdb after"); }),
            change(stick.db, [&](SaveContext &) {
                engineDj.letsGoAfterARefusal(700ms, [&] { write(stick.db, theirs); });
                // A loaded machine, slower to the first try than the hold
                // lasts: the hold is the wait's, it has to outlast nothing
                // before it.
                std::this_thread::sleep_for(900ms);
                return writes(stick.db, "db after");
            }),
        });
        check(read(stick.db) == theirs, what + ": m.db stays theirs");
        check(result.error.contains("another program changed the Engine library") && read(stick.pdb) == "pdb before",
              what + ": the save says so and puts export.pdb back: " + result.error.toStdString());
    }
    {
        // In the wait of the rollback.
        const Stick stick("theirs_in_the_rollback");
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) { return writes(stick.db, "db after"); }),
            change(stick.pdb, [&](SaveContext &) {
                (void)writes(stick.pdb, "pdb after");
                other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        other.reset();
        check(read(stick.db) == "theirs", "changed in the wait of the rollback, m.db stays theirs");
        leftToThem(stick, result, "the Engine library", "in the rollback");
        undoPutsBack(stick, result);
    }
    {
        // A file the save created, to be removed again.
        const Stick stick("theirs_created");
        const fs::path cover = stick.pioneer / "cover.jpg";
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({change(stick.pdb, [&](SaveContext &ctx) {
            ctx.protectForThisChange(pathToUtf8(cover));
            write(cover, "a cover");
            (void)writes(stick.pdb, "pdb after");
            other = std::make_unique<HeldAndChanged>(cover, cover, 800ms, true);
            return ChangeOutcome::failure("refused on purpose");
        })});
        other.reset();
        check(fs::exists(cover) && read(cover) == "theirs", "a created file changed meanwhile is not removed");
        leftToThem(stick, result, "the rekordbox library", "a created file");
    }
    {
        // Written by the save already, and changed while it waits for
        // another file, which it then gets.
        const Stick stick("theirs_beside");
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) { return writes(stick.db, "db after"); }),
            change(stick.pdb, [&](SaveContext &) {
                other = std::make_unique<HeldAndChanged>(stick.pdb, stick.db, 800ms, true);
                check(writes(stick.pdb, "pdb after").ok, "export.pdb is written after the wait");
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        other.reset();
        check(read(stick.db) == "theirs", "changed while the save waited for export.pdb, m.db stays theirs");
        leftToThem(stick, result, "the Engine library", "beside the wait");
    }
    {
        // Seabass's own writes before, in and after a wait are no change
        // by another program.
        const Stick stick("ours");
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) { return writes(stick.db, "db after"); }),
            change(stick.pdb, [&](SaveContext &ctx) {
                ctx.protectForThisChange(pathToUtf8(stick.db));
                (void)writes(stick.db, "db again");
                other = std::make_unique<HeldAndChanged>(stick.pdb, fs::path(), 800ms, true);
                check(writes(stick.pdb, "pdb after").ok, "export.pdb is written after the wait");
                other.reset();
                (void)writes(stick.db, "db at last");
                other = std::make_unique<HeldAndChanged>(stick.db, fs::path(), 800ms, true);
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        other.reset();
        check(result.rolledBack && stick.before(), "Seabass's own writes go back whole: " + result.error.toStdString());
        check(!result.error.contains("another program") && recordsOn(stick) == 0, "with nobody blamed and no record left");
    }
    {
        // The commit of a large save.
        const Stick stick("theirs_large");
        SaveLoopResult result;
        {
            std::unique_ptr<HeldAndChanged> other;
            result = largeSave(stick, [&] { other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true); });
        }
        check(read(stick.db) == "theirs", "changed before the commit of a large save, m.db stays theirs");
        leftToThem(stick, result, "the Engine library", "a large save");
    }
    // Changed after the scratch copy was made, and let go of before the
    // commit: nothing is left to wait for, and it is still theirs (#271).
    enum class Theirs { Held, Written, SameSizeAndTime, SameStep, Log, Removed };
    for (const auto &[theirs, what] : std::initializer_list<std::pair<Theirs, std::string>>{
             {Theirs::Held, "held, written and let go before the commit"},
             {Theirs::Written, "written before the commit"},
             {Theirs::SameSizeAndTime, "written before the commit with the same size and time"},
             {Theirs::SameStep, "written before the commit past its first bytes, in the same two seconds"},
             {Theirs::Log, "a log written before the commit"},
             {Theirs::Removed, "removed before the commit"},
         }) {
        for (const bool fails : {false, true}) {
            const std::string when = what + (fails ? ", and the save fails" : "");
            const Stick stick("theirs_before_the_commit");
            const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
            const std::string sameSize = "theirs" + stick.dbBefore.substr(6);
            std::string expected = "theirs";
            std::optional<testing::OneTimeStep> step;
            if (theirs == Theirs::SameStep) {
                step.emplace(0s);  // the clock in that very second
            }
            const SaveLoopResult result = stick.save({
                change(stick.pdb, [&](SaveContext &) { return writes(stick.pdb, "pdb after"); }),
                change(stick.db, [&, theirs = theirs](SaveContext &ctx) {
                    auto &session = sharedFormatWriteSession(ctx, "engine", pathToUtf8(stick.engine), 1000, "test");
                    check(session.usesScratch(), "the large save writes a scratch copy");
                    write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", "db after");
                    session.noteItemApplied();
                    const auto time = fs::last_write_time(stick.db);
                    switch (theirs) {
                    case Theirs::Held: {
                        const HeldAndChanged other(stick.db, stick.db);
                        std::this_thread::sleep_for(1000ms);
                        break;
                    }
                    case Theirs::Written:
                        write(stick.db, "theirs");
                        break;
                    case Theirs::SameSizeAndTime:
                        write(stick.db, sameSize);
                        fs::last_write_time(stick.db, time);
                        expected = sameSize;
                        break;
                    case Theirs::SameStep:
                        // A commit in WAL mode leaves size and header (#492).
                        expected = stick.dbBefore.substr(0, 5000) + sameSize.substr(0, stick.dbBefore.size() - 5000);
                        write(stick.db, expected);
                        break;
                    case Theirs::Log:
                        write(wal, "their log");
                        expected = stick.dbBefore;
                        break;
                    case Theirs::Removed:
                        fs::remove(stick.db);
                        break;
                    }
                    return ChangeOutcome::success();
                }),
                change(stick.pdb, [&](SaveContext &) {
                    return fails ? ChangeOutcome::failure("refused on purpose") : ChangeOutcome::success();
                }),
            });
            step.reset();
            if (theirs == Theirs::Removed) {
                check(!fs::exists(stick.db), when + ", m.db stays removed");
            } else {
                check(read(stick.db) == expected, when + ", m.db stays theirs");
            }
            check(fs::exists(wal) == (theirs == Theirs::Log) && (theirs != Theirs::Log || read(wal) == "their log"),
                  "with the log they left");
            leftToThem(stick, result, "the Engine library", when);
            undoPutsBack(stick, result);
        }
    }
#if !defined(_WIN32)
    // A file that can no longer be looked at is not one another program
    // changed, and nothing is put over it (#418): a log that may be there
    // now, and m.db itself.
    for (const bool itsLog : {true, false}) {
        const std::string what = std::string(itsLog ? "m.db's log" : "m.db") + " cannot be looked at before the commit";
        const Stick stick("not_looked_at");
        const fs::path file = itsLog ? pathFromUtf8(pathToUtf8(stick.db) + "-wal") : stick.db;
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &ctx) {
            auto &session = sharedFormatWriteSession(ctx, "engine", pathToUtf8(stick.engine), 1000, "test");
            check(session.usesScratch(), "the large save writes a scratch copy");
            write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", "db after");
            session.noteItemApplied();
            testing::makeUnlookable(file);
            return ChangeOutcome::success();
        })});
        const std::string said = result.error.toStdString();
        check(said.find(pathToUtf8(file.filename()) + " could not be looked at") != std::string::npos, what + ", that is said: " + said);
        check(said.find("another program") == std::string::npos, what + ", nobody is blamed");
        check(fs::is_symlink(file) && (!itsLog || read(stick.db) == stick.dbBefore), what + ", nothing is put over it");
    }
    {
        // And in a wait: m.db is held, and then cannot be looked at. The
        // change's rollback stops there; the save's puts it back.
        const Stick stick("not_looked_at_in_a_wait");
        int asked = 0;
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            const ChangeOutcome wrote = writes(stick.db, "db after");
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                if (pathFromUtf8(path) != stick.db || asked > 3) {
                    return false;
                }
                if (++asked > 3) {
                    testing::makeUnlookable(stick.db);
                    return false;
                }
                return true;
            };
            return wrote.ok ? ChangeOutcome::failure("refused on purpose") : wrote;
        })});
        infrastructure::fileIsOpenForTesting() = nullptr;
        const std::string said = result.error.toStdString();
        check(asked > 3, "the rollback waited for m.db");
        check(said.find("another program") == std::string::npos, "not looked at in a wait, nobody is blamed: " + said);
        check(result.rolledBack && stick.before(), "and m.db is back in the end");
    }
#endif
    {
        // The same for export.pdb, which a large save copies too.
        const Stick stick("theirs_pdb_before_the_commit");
        write(stick.pdb, stick.dbBefore);
        const SaveLoopResult result = stick.save({change(stick.pdb, [&](SaveContext &ctx) {
            auto &session = sharedFormatWriteSession(ctx, "rekordbox", pathToUtf8(stick.pioneer), 1000, "test");
            check(session.usesScratch(), "export.pdb gets a scratch copy");
            write(pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb", "pdb after");
            session.noteItemApplied();
            write(stick.pdb, "theirs");
            return ChangeOutcome::success();
        })});
        check(read(stick.pdb) == "theirs" && result.error.contains("another program changed the rekordbox library"),
              "export.pdb written before the commit stays theirs: " + result.error.toStdString());
    }
    // Seabass's own writes are nobody else's: m.db and its log in place
    // (emptied: a copy is taken only of an m.db without rows in a log),
    // then two changes through the scratch copy. Nor is another time on
    // the same bytes: FAT gives m.db one when a connection to it closes.
    for (const bool fails : {false, true}) {
        for (const bool touched : {false, true}) {
            const std::string what = std::string(fails ? "a large save that fails" : "a large save") + (touched ? ", m.db with another time" : "");
            const Stick stick("own_writes");
            const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
            write(wal, "wal before");
            const std::string direct(stick.dbBefore.size(), 'd');
            const auto scratch = [&](const std::string &expected, const std::string &bytes) {
                return change(stick.db, [&, expected, bytes](SaveContext &ctx) {
                    auto &session = sharedFormatWriteSession(ctx, "engine", pathToUtf8(stick.engine), 1000, "test");
                    const fs::path file = pathFromUtf8(session.writeRoot()) / "Database2" / "m.db";
                    check(session.usesScratch() && read(file) == expected, what + " goes on from what it wrote");
                    write(file, bytes);
                    session.noteItemApplied();
                    if (touched) {
                        fs::last_write_time(stick.db, fs::last_write_time(stick.db) + 8s);
                    }
                    return ChangeOutcome::success();
                });
            };
            const SaveLoopResult result = stick.save({
                change(stick.db, [&](SaveContext &) {
                    (void)writes(wal, "");
                    return writes(stick.db, direct);
                }),
                scratch(direct, "first"),
                scratch("first", "second"),
                change(stick.pdb, [&](SaveContext &) {
                    return fails ? ChangeOutcome::failure("refused on purpose") : writes(stick.pdb, "pdb after");
                }),
            });
            check(!result.error.contains("another program"), what + " blames nobody: " + result.error.toStdString());
            if (fails) {
                check(result.rolledBack && stick.before() && read(wal) == "wal before" && recordsOn(stick) == 0, what + " goes back whole");
            } else {
                check(result.error.isEmpty() && read(stick.db) == "second", what + " lands: " + result.error.toStdString());
            }
        }
    }
    {
        // Only m.db's time moves while the commit waits for it to be let go
        // of: the same bytes are no change (FAT, an indexer).
        const Stick stick("touched_while_held");
        std::unique_ptr<OpenElsewhere> open;
        std::thread touch;
        const std::uint64_t waitedBefore = infrastructure::openFileWaits();
        const SaveLoopResult result = largeSave(stick, [&] {
            open = std::make_unique<OpenElsewhere>(stick.db, 1500ms);
            touch = std::thread([&] {
                std::this_thread::sleep_for(500ms);
                fs::last_write_time(stick.db, fs::last_write_time(stick.db) + 8s);
            });
        });
        check(touch.joinable(), "the commit ran, and with it the other program's touch");
        if (touch.joinable()) {
            touch.join();
        }
        open.reset();
        check(infrastructure::openFileWaits() > waitedBefore, "the commit did wait for m.db");
        check(result.error.isEmpty() && read(stick.db) == "db after",
              "m.db with another time while the commit waits for it is written: " + result.error.toStdString());
    }
    {
        // A commit with no stamped scratch source has nothing but the
        // size and time of m.db to go by, and that still applies.
        const Stick stick("commit_without_source");
        const fs::path scratch = testing::scratchRoot() / "seabass_open_file_commit_without_source.db";
        write(scratch, "db after");
        std::unique_ptr<HeldAndChanged> other;
        bool committed = true;
        // The change declares export.pdb only: nothing else watches m.db.
        const SaveLoopResult result = stick.save({change(stick.pdb, [&](SaveContext &ctx) {
            other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
            committed = ctx.commitScratchCopy(pathToUtf8(scratch), pathToUtf8(stick.db));
            return ChangeOutcome::failure("refused on purpose");
        })});
        other.reset();
        check(!committed, "a commit with no scratch source stops when m.db changed meanwhile: " + result.error.toStdString());
        check(read(stick.db) == "theirs", "and m.db stays as the other program left it");
        fs::remove(scratch);
    }
    // A stick pulled after the scratch copy was made is nobody's change.
    for (const bool back : {false, true}) {
        const Stick stick("pulled_before_the_commit");
        const fs::path away = testing::scratchRoot() / "seabass_open_file_pulled_before_away";
        fs::remove_all(away);
        const SaveLoopResult result = largeSave(stick, [&] {
            moveStick(stick.root, away);
            if (back) {
                moveStick(away, stick.root);
            }
        });
        check(!result.error.contains("another program"), "a stick pulled before the commit, nobody is blamed: " + result.error.toStdString());
        if (back) {
            check(result.error.isEmpty() && read(stick.db) == "db after", "and one that is back is written");
        } else {
            check(!result.rolledBack && !result.error.isEmpty(), "and the save does not claim to be undone");
            moveStick(away, stick.root);
            check(read(stick.db) == stick.dbBefore, "and m.db is as it was");
            undoPutsBack(stick, result);
        }
        fs::remove_all(away);
    }
    {
        // A file noted as moved, and removed by somebody before the move.
        const Stick stick("moved_gone");
        const fs::path was = stick.root / "Contents" / "old.mp3";
        write(was, "a song");
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &ctx) {
            (void)writes(stick.db, "db after");
            ctx.noteMoved(pathToUtf8(was), pathToUtf8(stick.root / "Contents" / "new.mp3"), "open-file-test");
            fs::remove(was);
            return ChangeOutcome::failure("refused on purpose");
        })});
        check(result.rolledBack && stick.before() && recordsOn(stick) == 0,
              "a move with no file left to move back does not fail the rollback: " + result.error.toStdString());
    }
    // m.db with a log beside it: never one program's database beside the
    // other's log.
    // Each also as a save that looks late, as on a loaded machine or where a
    // flush takes long: the other program must still be seen to have changed
    // m.db.
    for (const auto [inRollback, lateBy] :
         std::initializer_list<std::pair<bool, std::chrono::milliseconds>>{{false, 0ms}, {false, 1000ms}, {true, 0ms}, {true, 500ms}}) {
        const Stick stick("theirs_with_a_log");
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path shm = pathFromUtf8(pathToUtf8(stick.db) + "-shm");
        write(wal, "wal before");
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            (void)writes(wal, "wal after");
            write(shm, "shm");
            if (inRollback) {
                (void)writes(stick.db, "db after");
                other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
                std::this_thread::sleep_for(lateBy);
                return ChangeOutcome::failure("refused on purpose");
            }
            other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
            std::this_thread::sleep_for(lateBy);
            return writes(stick.db, "db after");
        })});
        other.reset();
        leftToThem(stick, result, "the Engine library", std::string("a log, in ") + (inRollback ? "a rollback" : "a write") + (lateBy > 0ms ? " begun late" : ""));
        check(read(stick.db) == "theirs", "m.db stays theirs");
        if (inRollback) {
            check(!fs::exists(wal), "the log put back before that is not left beside it");
        } else {
            check(!fs::exists(wal), "nor is the log m.db had when it was written");
        }
    }
    // The rollback's on FAT, whose time does not tell a write for two
    // seconds: a held m.db cannot be read then, so its log is still under
    // its own name when m.db turns out to be theirs. It is ours and goes
    // aside; a log they wrote themselves stays theirs. With no step the time
    // tells at once, and it ends the same.
    // `refused`: SQLite's settling fails at once, so m.db is still held at the
    // last resort; else the read of it for a copy waits until it is let go.
    for (const auto &[oneStep, refused] : {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}, std::pair{false, false}}) {
        for (const char *suffix : {"-wal", "-journal"}) {
            for (const bool theirOwn : {false, true}) {
                const std::string what = std::string("theirs in the rollback") + (oneStep ? ", in one step" : "") + (refused ? ", not settled, " : ", ") + suffix
                                         + (theirOwn ? ", with a log of their own" : "");
                std::optional<testing::OneTimeStep> step;
                if (oneStep) {
                    step.emplace(1s);
                }
                const Stick stick("theirs_and_our_log");
                const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
                write(log, logBytes(log, "log before"));
                infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, refused);
                std::unique_ptr<HeldAndChanged> other;
                const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
                    (void)writes(log, logBytes(log, "log after"));
                    (void)writes(stick.db, "db after");
                    other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, theirOwn ? log : fs::path());
                    return ChangeOutcome::failure("refused on purpose");
                })});
                other.reset();
                infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
                check(read(stick.db) == "theirs", what + ": m.db stays theirs");
                if (theirOwn) {
                    check(fs::exists(log) && read(log) == logBytes(log, "their log"), what + ": and so does their log");
                } else {
                    check(!fs::exists(log), what + ": ours is not left beside it");
                }
                leftToThem(stick, result, "the Engine library", what);
            }
        }
    }
    // The same, at each moment Seabass looks at m.db or its log, not when a
    // clock says so: they write their log at the k-th look, and m.db at once or
    // some looks later. Their log is never taken for the older one (#517). Or
    // they write m.db alone: the log beside it is Seabass's, and goes aside.
    // Or they take and write m.db between Seabass's two looks at it and let go
    // at once: that they had it to themselves is still known (#523).
    // Left out: a log they wrote before Seabass first looked, and m.db after.
    int theirsLeft = 0;
    int eitherLeft = 0;
    int before = 0;
#if !defined(_WIN32)
    for (const bool inUndo : {false, true}) {
        for (const char *suffix : {"-wal", "-journal"}) {
            for (const auto &[later, alone, brief] : {std::tuple{0, false, false}, std::tuple{9, false, false}, std::tuple{0, true, false}, std::tuple{0, true, true}}) {
                // Let go of at once, it is seen by a single look. Only at the
                // first ones is that enough: they are kept to go by.
                if (brief && inUndo) {
                    continue;
                }
                for (int k = later == 0 ? 1 : 4; k <= (brief ? 4 : 12); ++k) {  // the first looks: m.db, -wal, -journal
                    const Stick stick("theirs_at_each_look");
                    const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
                    const fs::path dir = stick.root / "Seabass" / "backups";
                    const std::string id = infrastructure::backup::FilesystemBackupStore(pathToUtf8(dir)).backup({pathToUtf8(stick.db)}, "engine").id;
                    write(log, logBytes(log, "log before"));
                    std::recursive_mutex lock;
                    bool open = false;
                    int looks = 0;
                    std::optional<Clock::time_point> closes;
                    const auto holds = [&, later = later, alone = alone](const std::string &path) {
                        const std::lock_guard<std::recursive_mutex> guard(lock);
                        const fs::path file = pathFromUtf8(path);
                        if (!open || (file != stick.db && file != log)) {
                            return false;
                        }
                        ++looks;
                        if (looks == k && !alone) {
                            write(log, logBytes(log, "their log"));
                        }
                        if (looks == k + later) {
                            write(stick.db, "theirs");
                            closes = Clock::now() + 60ms;
                        }
                        open = !closes || Clock::now() < *closes;
                        return open && file == stick.db;
                    };
                    // They have it only from the k-th look on, and let go once
                    // they were seen to have it, or by the next look.
                    bool has = false;
                    int reads = 0;
                    const auto briefly = [&](const std::string &path, bool asked) {
                        const std::lock_guard<std::recursive_mutex> guard(lock);
                        const fs::path file = pathFromUtf8(path);
                        if (!open || (file != stick.db && file != log)) {
                            return false;
                        }
                        if (!has && !asked && ++looks == k) {
                            write(stick.db, "theirs");
                            has = true;
                        }
                        if (!has || file != stick.db) {
                            return false;
                        }
                        reads += asked ? 0 : 1;
                        open = !asked && reads < 2;
                        return asked || reads < 2;
                    };
                    if (brief) {
                        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return briefly(path, true); };
                        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) { return briefly(path, false); };
                    } else {
                        infrastructure::fileIsOpenForTesting() = holds;
                        infrastructure::fileIsUnreadableForTesting() = holds;
                    }
                    const auto theyOpenIt = [&] {
                        const std::lock_guard<std::recursive_mutex> guard(lock);
                        open = looks == 0;
                    };
                    std::shared_ptr<PendingChange> work;
                    if (inUndo) {
                        write(log, logBytes(log, "log after"));
                        write(stick.db, "db after");
                        infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting([&](const std::string &) { theyOpenIt(); });
                        work = std::make_shared<RestoreBackupsChange>(
                            std::vector<UndoableBackup>{{pathToQString(dir), QString::fromStdString(id)}});
                    } else {
                        work = change(stick.db, [&](SaveContext &) {
                            (void)writes(log, logBytes(log, "log after"));
                            (void)writes(stick.db, "db after");
                            theyOpenIt();
                            return ChangeOutcome::failure("refused on purpose");
                        });
                    }
                    const SaveLoopResult result = stick.save({work});
                    infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting(nullptr);
                    infrastructure::fileIsOpenForTesting() = nullptr;
                    infrastructure::fileIsUnreadableForTesting() = nullptr;
                    const std::string what = std::string(inUndo ? "an undo" : "a rollback") + ", their " + suffix + " at look " + std::to_string(k)
                                             + (brief ? ", m.db alone and let go at once" : alone ? ", m.db alone" : ", m.db " + std::to_string(later) + " looks later");
                    if (read(stick.db) == "theirs" && alone) {
                        ++theirsLeft;
                        // Written while Seabass took its first looks, the log
                        // may be of either, and that is said.
                        const bool either = result.error.contains(QStringLiteral("may be an older one"));
                        eitherLeft += either ? 1 : 0;
                        check(fs::exists(log) == either, what + ": ours is not left beside it: " + result.error.toStdString());
                    } else if (read(stick.db) == "theirs") {
                        ++theirsLeft;
                        check(read(log) == logBytes(log, "their log"), what + ": their log stays: " + result.error.toStdString());
                    } else {
                        ++before;
                        check(k <= 2 && later == 0, what + ": only before the first look can it not be told");
                    }
                }
            }
        }
    }
    check(theirsLeft >= 115, "they wrote m.db in most of them: " + std::to_string(theirsLeft));
    check(eitherLeft > 0 && eitherLeft <= 12, "a log that may be of either is rare: " + std::to_string(eitherLeft) + ", " + std::to_string(before) + " before the first look");
#endif
#if !defined(_WIN32)
    // Both held, and in the save's wait for export.pdb they write m.db and let
    // go between the wait's looks at it and at its log: the log may be of
    // either, so it stays, and that is said (#523).
    for (const char *suffix : {"-wal", "-journal"}) {
        const std::string what = std::string("m.db written between the looks of the wait for export.pdb, ") + suffix;
        const Stick stick("written_between_looks");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
        std::recursive_mutex lock;
        bool held = true;
        bool waits = false;
        const auto holds = [&](const std::string &path, bool asked) {
            const std::lock_guard<std::recursive_mutex> guard(lock);
            const fs::path file = pathFromUtf8(path);
            waits = waits || (held && asked && file == stick.pdb);
            if (held && waits && !asked && file == log) {
                held = false;
                write(stick.db, "theirs");
            }
            return held && (file == stick.db || file == stick.pdb);
        };
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            (void)writes(log, logBytes(log, "log after"));
            (void)writes(stick.db, "db after");
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return holds(path, true); };
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) { return holds(path, false); };
            (void)writes(stick.pdb, "pdb after");
            return ChangeOutcome::failure("refused on purpose");
        })});
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        check(!held, what + ": the wait looked at the log");
        check(read(stick.db) == "theirs", what + ": m.db stays theirs");
        check(fs::exists(log), what + ": and the log beside it: " + result.error.toStdString());
        check(result.error.contains(QStringLiteral("may be an older one")), what + ": which may be ours, and that is said: " + result.error.toStdString());
    }
    // The same, and it is their log they let go of right after the wait's look
    // at it; m.db they write later. Their hold of the log was not asked about
    // in time, so it may be theirs (#517).
    for (const char *suffix : {"-wal", "-journal"}) {
        const std::string what = std::string("their log let go of right after the wait's look, ") + suffix;
        const Stick stick("log_let_go_at_once");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
        std::recursive_mutex lock;
        bool held = true;
        bool waits = false;
        bool seen = false;
        std::optional<Clock::time_point> theyWrite;
        const auto holds = [&](const std::string &path, bool asked) {
            const std::lock_guard<std::recursive_mutex> guard(lock);
            const fs::path file = pathFromUtf8(path);
            waits = waits || (held && asked && file == stick.pdb);
            if (held && theyWrite && Clock::now() > *theyWrite) {
                held = false;
                write(stick.db, "theirs");
            }
            if (held && waits && !asked && file == log && !seen) {
                seen = true;
                theyWrite = Clock::now() + 200ms;
                return true;
            }
            return held && (file == stick.db || file == stick.pdb);
        };
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            (void)writes(log, logBytes(log, "log after"));
            (void)writes(stick.db, "db after");
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return holds(path, true); };
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) { return holds(path, false); };
            (void)writes(stick.pdb, "pdb after");
            return ChangeOutcome::failure("refused on purpose");
        })});
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        check(seen && !held, what + ": the wait looked at the log, and they wrote m.db");
        check(read(stick.db) == "theirs", what + ": m.db stays theirs");
        check(fs::exists(log), what + ": and the log beside it: " + result.error.toStdString());
        check(result.error.contains(QStringLiteral("may be an older one")), what + ": and that is said: " + result.error.toStdString());
    }
#endif
    // Both held, and the wait is for export.pdb: that m.db is theirs is known
    // before anything of it is put back, or in the save itself already. Our
    // log goes aside all the same.
    for (const auto &[oneStep, inRollback] : {std::pair{true, true}, std::pair{true, false}, std::pair{false, true}, std::pair{false, false}}) {
        for (const char *suffix : {"-wal", "-journal"}) {
            for (const bool theirOwn : {false, true}) {
                const std::string what = std::string("both held, theirs seen in the wait for export.pdb") + (inRollback ? ", in the rollback" : ", in the save")
                                         + (oneStep ? ", in one step, " : ", ") + suffix + (theirOwn ? ", with a log of their own" : "");
                std::optional<testing::OneTimeStep> step;
                if (oneStep) {
                    step.emplace(1s);
                }
                const Stick stick("theirs_seen_before");
                const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
                std::unique_ptr<HeldAndChanged> other;
                const SaveLoopResult result = stick.save({
                    change(stick.db, [&](SaveContext &) {
                        (void)writes(log, logBytes(log, "log after"));
                        return writes(stick.db, "db after");
                    }),
                    change(stick.pdb, [&](SaveContext &) {
                        if (inRollback) {
                            (void)writes(stick.pdb, "pdb after");
                        }
                        other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, theirOwn ? log : fs::path(), stick.pdb);
                        if (!inRollback) {
                            (void)writes(stick.pdb, "pdb after");
                        }
                        return ChangeOutcome::failure("refused on purpose");
                    }),
                });
                other.reset();
                check(read(stick.db) == "theirs", what + ": m.db stays theirs");
                if (theirOwn) {
                    check(fs::exists(log) && read(log) == logBytes(log, "their log"), what + ": and so does their log");
                } else {
                    check(!fs::exists(log), what + ": ours is not left beside it");
                }
                leftToThem(stick, result, "the Engine library", what);
            }
        }
    }
    // They have the log to themselves as well before Seabass first looks: it
    // may be theirs, so it stays. First seen in the save's wait, and by the
    // rollback, which keeps SQLite from them: it removes a -wal it cannot read.
    for (const auto &[suffix, inRollback] : {std::pair{"-wal", false}, std::pair{"-journal", false}, std::pair{"-wal", true}, std::pair{"-journal", true}}) {
        const std::string what = std::string("their log held from the start") + (inRollback ? " of the rollback, " : ", ") + suffix;
        const Stick stick("their_log_held");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + suffix);
        std::unique_ptr<HeldAndChanged> other;
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            if (inRollback) {
                (void)writes(stick.db, "db after");
            }
            write(log, logBytes(log, "their log"));
            other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, fs::path(), log);
            if (!inRollback) {
                (void)writes(stick.db, "db after");
            }
            return ChangeOutcome::failure("refused on purpose");
        })});
        other.reset();
        check(read(stick.db) == "theirs", what + ": m.db stays theirs");
        check(fs::exists(log) && read(log) == logBytes(log, "their log"), what + ": and their log beside it");
        check(result.error.contains(QStringLiteral("may be an older one")), what + ": which may be ours, and that is said: " + result.error.toStdString());
        leftToThem(stick, result, "the Engine library", what);
    }
    // m.db held when the undo comes to it, and written: known before anything
    // of it is put back (#500). The log the save left goes aside there too,
    // and without one it is no different.
    for (const bool carryOn : {false, true}) {
        for (const bool oneStep : {true, false}) {
            for (const std::string left : {"-wal", "-journal", ""}) {
                for (const bool theirOwn : {false, true}) {
                    const std::string what = std::string(carryOn ? "Carry On's put-back" : "Undo") + " finds m.db held" + (oneStep ? ", in one step, " : ", ")
                                             + (left.empty() ? "no log" : left) + (theirOwn ? ", with a log of their own" : "");
                    std::optional<testing::OneTimeStep> step;
                    if (oneStep) {
                        step.emplace(1s);
                    }
                    const Stick stick("undo_finds_it_held");
                    const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + (left.empty() ? "-wal" : left));
                    // Two records: the undo puts export.pdb back first, and
                    // comes to m.db after that.
                    const SaveLoopResult saved = stick.save({change(stick.db, [&](SaveContext &) {
                        write(stick.db, "after");
                        if (!left.empty()) {
                            write(log, logBytes(log, "log after"));
                        }
                        return ChangeOutcome::success();
                    })});
                    const SaveLoopResult later = stick.save({change(stick.pdb, [&](SaveContext &) {
                        write(stick.pdb, "after");
                        return ChangeOutcome::success();
                    })});
                    check(saved.error.isEmpty() && later.error.isEmpty() && fs::exists(log) == !left.empty() && read(stick.db) == "after",
                          what + ": saved first: " + saved.error.toStdString() + later.error.toStdString());
                    auto backups = saved.backups;
                    backups.insert(backups.end(), later.backups.begin(), later.backups.end());
                    const auto undo = std::make_shared<RestoreBackupsChange>(backups);
                    if (carryOn) {
                        undo->keepWrittenTimes();
                    }
                    std::unique_ptr<HeldAndChanged> other;
                    infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                        if (!other && pathFromUtf8(path) == pathFromUtf8(pathToUtf8(stick.pdb) + ".tmp-seabass-write")) {
                            other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, theirOwn ? log : fs::path());
                        }
                        return 0;
                    });
                    const SaveLoopResult undone = stick.save({undo});
                    infrastructure::setDurableStepFailureForTests(nullptr);
                    check(other != nullptr && !undone.error.isEmpty(), what + ": it was held before the undo came to it");
                    other.reset();
                    check(read(stick.db) == "theirs", what + ": m.db stays theirs");
                    if (theirOwn) {
                        check(fs::exists(log) && read(log) == logBytes(log, "their log"), what + ": and so does their log");
                    } else {
                        check(!fs::exists(log), what + ": ours is not left beside it");
                    }
                    check(undone.error.contains("the Engine library could not be put back: another program changed it"), what + ": said: " + undone.error.toStdString());
                }
            }
        }
    }
    // Another program has m.db to itself from when the undo comes to replace
    // it to the end, so nothing is written to it: the undo says that, and what to
    // do, once, and waits once.
    for (const std::string left : {"", "-wal"}) {
        for (const bool coarse : {false, true}) {
            const std::string what = "never written" + left + (coarse ? ", its time not telling" : "");
#if defined(_WIN32)
            if (coarse) {
                continue;  // the steps are simulated
            }
#endif
            const Stick stick("never_written");
            const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
            const fs::path dir = stick.root / "Seabass" / "backups";
            infrastructure::backup::FilesystemBackupStore store(pathToUtf8(dir));
            // Restored last record first: export.pdb, then m.db.
            const std::string engine = store.backup({pathToUtf8(stick.db)}, "engine").id;
            const std::string rekordbox = store.backup({pathToUtf8(stick.pdb)}, "rekordbox").id;
            write(stick.pdb, "pdb saved");
            write(stick.db, "db saved");
            if (!left.empty()) {
                write(log, "log saved");
            }
            std::optional<testing::OneTimeStep> step;
            if (coarse) {
                step.emplace(3600s);
            }
            std::unique_ptr<HeldAndChanged> other;
            // Right after the undo's own copy of m.db.
            infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting([&](const std::string &path) {
                if (!other && pathFromUtf8(path) == stick.db) {
                    other = std::make_unique<HeldAndChanged>(stick.db, fs::path(), ForGood, true);
                }
            });
            // Counted, not timed: a slow machine takes long for one wait too.
            int waits = 0;
            std::optional<infrastructure::WaitForOpenFiles> counted;
            counted.emplace([](const std::string &) { return false; }, [&] { ++waits; });
            const SaveLoopResult result = stick.save({std::make_shared<RestoreBackupsChange>(
                std::vector<UndoableBackup>{{pathToQString(dir), QString::fromStdString(engine)},
                                            {pathToQString(dir), QString::fromStdString(rekordbox)}})});
            counted.reset();
            infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting(nullptr);
            check(other != nullptr, what + ": it was held");
            other.reset();
            check(result.error
                      == "Undo Last Save stopped: the Engine library could not be put back: another program has it open. Nothing it had "
                         "restored was kept. Close that program, then press Undo Last Save again.",
                  what + ": said once: " + result.error.toStdString());
            check(result.rolledBack && read(stick.pdb) == "pdb saved" && read(stick.db) == "db saved"
                      && (left.empty() || read(log) == "log saved"),
                  what + ": all as before the undo");
            check(waits == 1, what + ": waited for once (" + std::to_string(waits) + " times)");
        }
    }
    // Held to the end of the wait: what to do about that comes first.
    for (const bool undo : {false, true}) {
        const Stick stick("held_to_the_end");
        std::unique_ptr<HeldAndChanged> other;
        SaveLoopResult result;
        if (undo) {
            bool ran = false;
            const SaveLoopResult saved = stick.save(writesBoth(stick, ran));
            check(saved.error.isEmpty() && ran, "saved first: " + saved.error.toStdString());
            // The undo has m.db back when it stops at export.pdb, and cannot
            // take that back.
            infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                if (other || pathFromUtf8(path) != pathFromUtf8(pathToUtf8(stick.pdb) + ".tmp-seabass-write")) {
                    return 0;
                }
                other = std::make_unique<HeldAndChanged>(stick.db, fs::path(), ForGood, true);
                return EIO;
            });
            result = stick.save({std::make_shared<RestoreBackupsChange>(saved.backups)});
            infrastructure::setDurableStepFailureForTests(nullptr);
            check(other != nullptr, "held to the end of an undo: it was held");
        } else {
            result = stick.save({change(stick.db, [&](SaveContext &) {
                (void)writes(stick.db, "db after");
                other = std::make_unique<HeldAndChanged>(stick.db, fs::path(), ForGood, true);
                return ChangeOutcome::failure("refused on purpose");
            })});
        }
        other.reset();
        const std::string said = result.error.toStdString();
        std::cout << "  held to the end" << (undo ? " of an undo" : "") << ", said: " << said << "\n";
        check(said.find(undo ? ". Close the other program without saving to the stick with it, then press Undo Last Save again."
                             : "To put it back, close the other program without saving to the stick with it, then press Discard and Undo Last Save.")
                  != std::string::npos,
              std::string("held to the end") + (undo ? " of an undo" : "") + ", close that program first: " + said);
    }
#if !defined(_WIN32)
    // The same of the log that goes aside at the end of the rollback: m.db was
    // seen to be theirs in the wait for export.pdb. They write one of their
    // own while something has ours, and that one stays, with nothing said.
    {
        const std::string what = "both held, our log held and then written by them";
        const testing::OneTimeStep step(1s);
        const Stick stick("our_log_then_theirs");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        std::unique_ptr<HeldAndChanged> other;
        std::optional<Clock::time_point> since;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) {
                (void)writes(log, "log after");
                return writes(stick.db, "db after");
            }),
            change(stick.pdb, [&](SaveContext &) {
                (void)writes(stick.pdb, "pdb after");
                other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, fs::path(), stick.pdb);
                infrastructure::fileIsOpenForTesting() = [&, theirs = infrastructure::fileIsOpenForTesting()](const std::string &path) {
                    // From the move on, which comes after export.pdb is back.
                    if (pathFromUtf8(path) != log || read(stick.db) != "theirs" || read(stick.pdb) != "pdb before") {
                        return theirs(path);
                    }
                    since = since.value_or(Clock::now());
                    if (Clock::now() - *since < 300ms) {
                        return true;
                    }
                    if (read(log) == "log after") {
                        write(log, "their own log");
                    }
                    return false;
                };
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        other.reset();
        check(since.has_value(), what + ": it was refused");
        check(fs::exists(log) && read(log) == "their own log", what + ": theirs stays");
        check(!result.error.contains("could not move its own log away"), what + ", and nothing is said of it: " + result.error.toStdString());
        leftToThem(stick, result, "the Engine library", what);
    }
    // Something has our log once m.db is theirs: for a moment, as a virus
    // scanner does, or for good. Or they write one of their own after all,
    // which is no log Seabass failed to move.
    enum class Log { ForAMoment, ForGood, ThenTheirs };
    for (const Log howLong : {Log::ForAMoment, Log::ForGood, Log::ThenTheirs}) {
        const bool forGood = howLong == Log::ForGood;
        const bool thenTheirs = howLong == Log::ThenTheirs;
        const std::string what = std::string("our log held ") + (forGood ? "for good" : thenTheirs ? "and then written by them" : "for a moment");
        // While the time can hide a write, nothing is moved until m.db is let go.
        const testing::OneTimeStep step(1s);
        const Stick stick("our_log_held");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        std::unique_ptr<HeldAndChanged> other;
        std::optional<Clock::time_point> since;
        bool refusedOnce = false;
        // SQLite would take a log away from a database as small as theirs.
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            (void)writes(log, "log after");
            (void)writes(stick.db, "db after");
            other = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
            infrastructure::fileIsOpenForTesting() = [&, theirs = infrastructure::fileIsOpenForTesting()](const std::string &path) {
                if (pathFromUtf8(path) != log || read(stick.db) != "theirs") {
                    return theirs(path);
                }
                since = since.value_or(Clock::now());
                const bool held = forGood || Clock::now() - *since < 700ms;
                refusedOnce = refusedOnce || held;
                if (!held && thenTheirs && read(log) == "log after") {
                    write(log, "their own log");
                }
                return held;
            };
            return ChangeOutcome::failure("refused on purpose");
        })});
        other.reset();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        check(refusedOnce, what + ": it was refused");
        if (thenTheirs) {
            check(fs::exists(log) && read(log) == "their own log", what + ": theirs stays");
        } else {
            check(fs::exists(log) == forGood, what + (forGood ? ": it stays" : ": it is moved after that"));
        }
        check(result.error.contains("could not move its own log away from the Engine library") == forGood,
              what + (forGood ? ", and that is said: " : ", and nothing is said of it: ") + result.error.toStdString());
        leftToThem(stick, result, "the Engine library", what);
    }
    // Both in one save, each beside its own library: our log held for good
    // beside m.db, and beside exportLibrary.db a log of theirs held from the
    // start, which may be ours. Each is said, the sure one first, and the way
    // out once (#523).
    {
        const std::string what = "a log of ours beside one library, and one that may be ours beside the other";
        const testing::OneTimeStep step(1s);
        const Stick stick("two_older_logs");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path oneLog = pathFromUtf8(pathToUtf8(one) + "-wal");
        write(one, std::string(1024 * 1024, 'o'));
        std::unique_ptr<HeldAndChanged> ofOne;
        std::unique_ptr<HeldAndChanged> ofEngine;
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) {
                (void)writes(log, "log after");
                return writes(stick.db, "db after");
            }),
            change(one, [&](SaveContext &) {
                write(oneLog, "their log");
                ofOne = std::make_unique<HeldAndChanged>(one, one, 800ms, true, fs::path(), oneLog);
                const auto heldOne = infrastructure::fileIsOpenForTesting();
                ofEngine = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
                const auto heldEngine = infrastructure::fileIsOpenForTesting();
                const auto either = [heldOne, heldEngine](const std::string &path) { return heldOne(path) || heldEngine(path); };
                infrastructure::fileIsUnreadableForTesting() = either;
                infrastructure::fileIsOpenForTesting() = [&, either](const std::string &path) {
                    // Ours, once m.db is theirs: held for good.
                    return (pathFromUtf8(path) == log && read(stick.db) == "theirs") || either(path);
                };
                (void)writes(one, "db after");
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        ofOne.reset();
        ofEngine.reset();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        const QString error = result.error;
        check(read(stick.db) == "theirs" && read(one) == "theirs", what + ": both libraries stay theirs");
        check(fs::exists(log) && fs::exists(oneLog), what + ": and both logs beside them: " + error.toStdString());
        const qsizetype sure = error.indexOf(QStringLiteral("Seabass could not move its own log away from the Engine library"));
        const qsizetype maybe = error.indexOf(QStringLiteral("The log beside the rekordbox library may be an older one"));
        check(sure >= 0 && maybe > sure, what + ": both are said, the sure one first: " + error.toStdString());
        check(error.count(QStringLiteral("may call it damaged")) == 2, what + ": each once: " + error.toStdString());
        check(error.count(QStringLiteral("Undo Last Save")) == 1, what + ": the way out once: " + error.toStdString());
    }
    // A log that may be ours, beside m.db, turns out to be theirs after the
    // rollback took it for that: they write it while the rollback waits for
    // our log beside exportLibrary.db, which is held for a moment. Nothing
    // is said of it then (#523).
    {
        const std::string what = "a log that may be ours, told as theirs after the rollback looked at it";
        const testing::OneTimeStep step(1s);
        const Stick stick("older_log_told_theirs");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path oneLog = pathFromUtf8(pathToUtf8(one) + "-wal");
        write(one, std::string(1024 * 1024, 'o'));
        std::unique_ptr<HeldAndChanged> ofOne;
        std::unique_ptr<HeldAndChanged> ofEngine;
        std::optional<Clock::time_point> since;
        bool theyWroteIt = false;
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
        const SaveLoopResult result = stick.save({
            change(one, [&](SaveContext &) {
                (void)writes(oneLog, "log after");
                return writes(one, "db after");
            }),
            change(stick.db, [&](SaveContext &) {
                write(log, "their log");
                ofEngine = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true, fs::path(), log);
                const auto heldEngine = infrastructure::fileIsOpenForTesting();
                ofOne = std::make_unique<HeldAndChanged>(one, one, 800ms, true);
                const auto heldOne = infrastructure::fileIsOpenForTesting();
                const auto either = [heldOne, heldEngine](const std::string &path) { return heldOne(path) || heldEngine(path); };
                infrastructure::fileIsUnreadableForTesting() = either;
                infrastructure::fileIsOpenForTesting() = [&, either](const std::string &path) {
                    if (pathFromUtf8(path) != oneLog || read(one) != "theirs") {
                        return either(path);
                    }
                    // Ours beside exportLibrary.db, held for a moment; during
                    // the wait they write their log beside m.db.
                    since = since.value_or(Clock::now());
                    // Not at the first ask: the wait looks once that is refused.
                    if (!theyWroteIt && Clock::now() - *since > 200ms) {
                        theyWroteIt = true;
                        write(log, "their later log");
                    }
                    return Clock::now() - *since < 700ms;
                };
                (void)writes(stick.db, "db after");
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        ofOne.reset();
        ofEngine.reset();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        const QString error = result.error;
        check(theyWroteIt, what + ": the rollback waited for our log beside exportLibrary.db: " + error.toStdString());
        check(read(stick.db) == "theirs" && fs::exists(log) && read(log) == "their later log",
              what + ": m.db and their log beside it stay theirs");
        check(!fs::exists(oneLog), what + ": ours beside exportLibrary.db is moved");
        check(!error.contains(QStringLiteral("may be an older one")) && !error.contains(QStringLiteral("could not move its own log")),
              what + ": nothing is said of a log of ours: " + error.toStdString());
    }
    // The same with our log beside m.db, which would not move, and that
    // they write after the rollback took it for ours: it is theirs now, and
    // holds what went back, so it is said as a log beside their library
    // (#523).
    {
        const std::string what = "a log of ours that would not move, then written by them";
        const testing::OneTimeStep step(1s);
        const Stick stick("our_log_then_theirs");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path oneLog = pathFromUtf8(pathToUtf8(one) + "-wal");
        write(one, std::string(1024 * 1024, 'o'));
        std::unique_ptr<HeldAndChanged> ofOne;
        std::unique_ptr<HeldAndChanged> ofEngine;
        std::optional<Clock::time_point> since;
        bool theyWroteIt = false;
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
        const SaveLoopResult result = stick.save({
            change(one, [&](SaveContext &) {
                (void)writes(oneLog, "log after");
                return writes(one, "db after");
            }),
            change(stick.db, [&](SaveContext &) {
                (void)writes(log, "log after");
                (void)writes(stick.db, "db after");
                ofEngine = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
                const auto heldEngine = infrastructure::fileIsOpenForTesting();
                ofOne = std::make_unique<HeldAndChanged>(one, one, 800ms, true);
                const auto heldOne = infrastructure::fileIsOpenForTesting();
                const auto either = [heldOne, heldEngine](const std::string &path) { return heldOne(path) || heldEngine(path); };
                infrastructure::fileIsUnreadableForTesting() = either;
                infrastructure::fileIsOpenForTesting() = [&, either](const std::string &path) {
                    // Ours beside m.db, once m.db is theirs: held for good.
                    if (pathFromUtf8(path) == log && read(stick.db) == "theirs") {
                        return true;
                    }
                    if (pathFromUtf8(path) != oneLog || read(one) != "theirs") {
                        return either(path);
                    }
                    // Ours beside exportLibrary.db, held for a moment; during
                    // the wait they write the log beside m.db.
                    since = since.value_or(Clock::now());
                    if (!theyWroteIt && Clock::now() - *since > 200ms) {
                        theyWroteIt = true;
                        write(log, "their later log");
                    }
                    return Clock::now() - *since < 700ms;
                };
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        ofOne.reset();
        ofEngine.reset();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        const QString error = result.error;
        check(theyWroteIt, what + ": the rollback waited for our log beside exportLibrary.db: " + error.toStdString());
        check(read(stick.db) == "theirs" && fs::exists(log) && read(log) == "their later log",
              what + ": m.db and the log beside it stay theirs");
        check(!error.contains(QStringLiteral("could not move its own log")), what + ": it is not said to be ours: " + error.toStdString());
        check(error.contains(QStringLiteral("A change log is still beside the Engine library and may no longer fit it"))
                  && error.contains(QStringLiteral("Don't save again before that")),
              what + ": it is said as a log beside their library: " + error.toStdString());
    }
    // The same where m.db is first found changed while the whole save is put
    // back: its change and exportLibrary.db's landed, a later one on
    // export.pdb fails. No list asks of m.db what its log is, so the log is
    // said as ours that would not move, not left unsaid (#523). The
    // libraries go back last change first, m.db before exportLibrary.db,
    // and they write its log while Seabass waits for ours beside
    // exportLibrary.db.
    {
        const std::string what = "a log of ours that would not move, written by them, m.db found changed in the put-back";
        const testing::OneTimeStep step(1s);
        const Stick stick("our_log_then_theirs_landed");
        const fs::path log = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path oneLog = pathFromUtf8(pathToUtf8(one) + "-wal");
        write(one, std::string(1024 * 1024, 'o'));
        std::unique_ptr<HeldAndChanged> ofOne;
        std::unique_ptr<HeldAndChanged> ofEngine;
        std::optional<Clock::time_point> since;
        bool engineLogHeld = false;
        bool theyWroteIt = false;
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
        const SaveLoopResult result = stick.save({
            change(one, [&](SaveContext &) {
                (void)writes(oneLog, "log after");
                return writes(one, "db after");
            }),
            change(stick.db, [&](SaveContext &) {
                (void)writes(log, "log after");
                return writes(stick.db, "db after");
            }),
            change(stick.pdb, [&](SaveContext &) {
                (void)writes(stick.pdb, "pdb after");
                ofEngine = std::make_unique<HeldAndChanged>(stick.db, stick.db, 800ms, true);
                const auto heldEngine = infrastructure::fileIsOpenForTesting();
                ofOne = std::make_unique<HeldAndChanged>(one, one, 800ms, true);
                const auto heldOne = infrastructure::fileIsOpenForTesting();
                const auto either = [heldOne, heldEngine](const std::string &path) { return heldOne(path) || heldEngine(path); };
                infrastructure::fileIsUnreadableForTesting() = either;
                infrastructure::fileIsOpenForTesting() = [&, either](const std::string &path) {
                    if (pathFromUtf8(path) == log && read(stick.db) == "theirs") {
                        engineLogHeld = true;
                        return true;
                    }
                    if (pathFromUtf8(path) != oneLog || read(one) != "theirs" || !engineLogHeld) {
                        return either(path);
                    }
                    since = since.value_or(Clock::now());
                    if (!theyWroteIt && Clock::now() - *since > 200ms) {
                        theyWroteIt = true;
                        write(log, "their later log");
                    }
                    return Clock::now() - *since < 700ms;
                };
                return ChangeOutcome::failure("refused on purpose");
            }),
        });
        ofOne.reset();
        ofEngine.reset();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        const QString error = result.error;
        check(theyWroteIt, what + ": the rollback waited for our log beside exportLibrary.db after ours beside m.db: "
                               + error.toStdString());
        check(read(stick.db) == "theirs" && fs::exists(log) && read(log) == "their later log",
              what + ": m.db and the log beside it stay theirs");
        check(error.contains(QStringLiteral("could not move its own log away from the Engine library"))
                  && !error.contains(QStringLiteral("A change log is still beside the Engine library")),
              what + ": it is said as our log that would not move: " + error.toStdString());
    }
#endif
    // A stick that goes while the save waits for export.pdb, with m.db
    // written already, is no change by another program.
    enum class Pull { Never, ForGood, Back, BackChanged, OtherStick, LogFolded };
    for (const auto &[pull, what] : std::initializer_list<std::pair<Pull, std::string>>{
             {Pull::Never, "never pulled: "},
             {Pull::ForGood, "pulled for good: "},
             {Pull::Back, "pulled, back before the rollback: "},
             {Pull::BackChanged, "pulled, back with their change: "},
             {Pull::OtherStick, "pulled, another stick in its place: "},
             {Pull::LogFolded, "not pulled, their m.db-wal folded in and gone: "},
         }) {
        const Stick stick("pulled");
        const Stick other("pulled_other");
        const fs::path away = testing::scratchRoot() / "seabass_open_file_pulled_away";
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        fs::remove_all(away);
        if (pull == Pull::LogFolded) {
            write(wal, "wal before");
        }
        write(other.pdb, "other pdb");
        write(other.db, "other db");
        const bool pulls = pull != Pull::Never && pull != Pull::LogFolded;
        int asked = 0;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &) { return writes(stick.db, "db after"); }),
            change(stick.pdb, [&](SaveContext &) {
                infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                    if (path != pathToUtf8(stick.pdb) || ++asked > 6) {
                        return false;
                    }
                    if (asked == 6 && pull == Pull::LogFolded) {
                        fs::remove(wal);
                    } else if (asked == 6 && pulls) {
                        if (pull == Pull::BackChanged) {
                            write(stick.db, "theirs");
                        }
                        moveStick(stick.root, away);
                    }
                    return asked < 6;
                };
                const ChangeOutcome outcome = writes(stick.pdb, "pdb after");
                infrastructure::fileIsOpenForTesting() = nullptr;
                check(asked >= 6 && outcome.ok != pulls, what + "export.pdb is waited for");
                if (pull == Pull::OtherStick) {
                    moveStick(other.root, stick.root);
                } else if (pulls && pull != Pull::ForGood) {
                    moveStick(away, stick.root);
                }
                return outcome.ok ? ChangeOutcome::failure("refused on purpose") : outcome;
            }),
        });
        const std::string error = what + result.error.toStdString();
        switch (pull) {
        case Pull::Never:
        case Pull::Back:
            check(result.rolledBack && stick.before(), what + "everything goes back");
            check(!result.error.contains("another program"), "and nobody is blamed: " + error);
            break;
        case Pull::ForGood:
            moveStick(away, stick.root);
            check(!result.rolledBack && result.error.contains("putting the stick back as it was before this save failed")
                      && result.error.contains("press Discard and Undo Last Save"),
                  "it says that putting back failed: " + error);
            check(!result.error.contains("another program") && !result.error.contains("are back"),
                  "and blames nobody: " + error);
            check(recordsOn(stick) > 0, what + "the undo records stay");
            undoPutsBack(stick, result);
            break;
        case Pull::BackChanged:
            check(read(stick.db) == "theirs", what + "m.db stays theirs");
            leftToThem(stick, result, "the Engine library", what);
            break;
        case Pull::OtherStick:
            check(read(stick.db) == "other db" && read(stick.pdb) == "other pdb", what + "nothing is written over on it");
            check(!result.rolledBack, "and the save does not claim to be undone: " + error);
            break;
        case Pull::LogFolded:
            check(read(stick.db) == "db after" && !fs::exists(wal), what + "m.db stays as it is");
            leftToThem(stick, result, "the Engine library", what);
            break;
        }
        std::error_code ec;
        fs::remove_all(away, ec);
    }
    // A stick that goes while the rollback removes a file the save created:
    // in the wait for it, and before it looked.
    for (const bool waits : {true, false}) {
        const std::string what = waits ? "pulled while a created file is removed: " : "pulled before a created file is looked for: ";
        const Stick stick("pulled_created");
        const fs::path away = testing::scratchRoot() / "seabass_open_file_pulled_created_away";
        const fs::path cover = stick.pioneer / "cover.jpg";
        std::error_code ec;
        fs::remove_all(away, ec);
        int asked = 0;
        const SaveLoopResult result = stick.save({change(cover, [&](SaveContext &) {
            write(cover, "a cover");
            if (!waits) {
                moveStick(stick.root, away);
                return ChangeOutcome::failure("refused on purpose");
            }
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                if (path != pathToUtf8(cover) || ++asked > 6) {
                    return false;
                }
                if (asked == 6) {
                    moveStick(stick.root, away);
                }
                return asked < 6;
            };
            return ChangeOutcome::failure("refused on purpose");
        })});
        infrastructure::fileIsOpenForTesting() = nullptr;
        check(!waits || asked >= 6, what + "it is waited for");
        moveStick(away, stick.root);
        check(fs::exists(cover), what + "the file is still on the stick");
        check(!result.rolledBack && result.error.contains("Undo Last Save") && !result.error.contains("another program"),
              "the save does not claim to be undone: " + result.error.toStdString());
        check(recordsOn(stick) > 0, "and the undo records stay");
        undoPutsBack(stick, result);
        check(!fs::exists(cover), "and the file is gone");
    }
    {
        // Another stick in its place, with no library but with a file where
        // the save wrote one.
        const Stick stick("no_library");
        const fs::path away = testing::scratchRoot() / "seabass_open_file_no_library_away";
        const fs::path song = stick.root / "Contents" / "song.mp3";
        std::error_code ec;
        fs::remove_all(away, ec);
        write(song, "song before");
        int asked = 0;
        int folds = 0;
        const SaveLoopResult result = stick.save({
            change(stick.db, [&](SaveContext &ctx) {
                ctx.noteWalDatabase(
                    pathToUtf8(stick.db),
                    [&folds](const std::string &) {
                        ++folds;
                        return std::optional<std::uint64_t>(0);
                    },
                    [] { return true; });
                return writes(stick.db, "db after");
            }),
            change(stick.pdb, [&](SaveContext &ctx) {
                ctx.protectForThisChange(pathToUtf8(song));
                (void)writes(song, "song after");
                infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                    if (path != pathToUtf8(stick.pdb) || ++asked > 6) {
                        return false;
                    }
                    if (asked == 6) {
                        moveStick(stick.root, away);
                        write(song, "another song");
                    }
                    return asked < 6;
                };
                return writes(stick.pdb, "pdb after");
            }),
        });
        infrastructure::fileIsOpenForTesting() = nullptr;
        check(asked >= 6 && read(song) == "another song", "a stick with no library in its place: its file is not written over");
        check(folds == 0, "and no log is folded there");
        check(!result.rolledBack && result.error.contains("Undo Last Save") && !result.error.contains("another program"),
              "and the save does not claim to be undone: " + result.error.toStdString());
        fs::remove_all(away, ec);
    }
    // The rollback removes a file the save made, or moves one back, and the
    // stick goes: it may come back, or one with no library but with a file
    // of that name is in its place.
    enum class Swap { Never, BackInTheWait, BackLater, OtherInTheWait, OtherBefore };
    for (const bool moved : {false, true}) {
        for (const auto &[swap, when] : std::initializer_list<std::pair<Swap, std::string>>{
                 {Swap::Never, "stick never pulled"},
                 {Swap::BackInTheWait, "stick pulled and back in the wait"},
                 {Swap::BackLater, "stick pulled in the wait, back after it"},
                 {Swap::OtherInTheWait, "another stick in the wait"},
                 {Swap::OtherBefore, "another stick before the rollback"},
             }) {
            const std::string what = (moved ? "a moved file, " : "a created file, ") + when + ": ";
            const Stick stick("swapped");
            const fs::path away = testing::scratchRoot() / "seabass_open_file_swapped_away";
            const fs::path was = stick.root / "Contents" / "old.mp3";
            const fs::path made = stick.root / "Contents" / "new.mp3";
            std::error_code ec;
            fs::remove_all(away, ec);
            if (moved) {
                write(was, "a song");
            }
            const auto otherStick = [&] {
                moveStick(stick.root, away);
                write(made, "theirs");  // as long as "a song"
            };
            int asked = 0;
            const SaveLoopResult result = stick.save({change(stick.db, [&, swap = swap](SaveContext &ctx) {
                (void)writes(stick.db, "db after");
                if (moved) {
                    ctx.noteMoved(pathToUtf8(was), pathToUtf8(made), "open-file-test");
                    fs::rename(was, made, ec);
                } else {
                    ctx.protectForThisChange(pathToUtf8(made));
                    write(made, "a song");
                }
                // Between the rollback of the change and that of the save.
                ctx.onThisChangeEnd([&, swap](bool) {
                    if (swap == Swap::BackLater) {
                        moveStick(away, stick.root);
                    }
                });
                if (swap == Swap::OtherBefore) {
                    otherStick();
                    return ChangeOutcome::failure("refused on purpose");
                }
                infrastructure::fileIsOpenForTesting() = [&, swap](const std::string &path) {
                    if (path != pathToUtf8(made) || ++asked > 8) {
                        return false;
                    }
                    if ((asked == 4 && swap == Swap::BackInTheWait) || (asked == 8 && swap == Swap::BackLater)) {
                        moveStick(stick.root, away);
                    } else if (asked == 6 && swap == Swap::BackInTheWait) {
                        moveStick(away, stick.root);
                    } else if (asked == 8 && swap == Swap::OtherInTheWait) {
                        otherStick();
                    }
                    return asked < 8;
                };
                return ChangeOutcome::failure("refused on purpose");
            })});
            infrastructure::fileIsOpenForTesting() = nullptr;
            check(swap == Swap::OtherBefore || asked >= 8, what + "it is waited for");
            check(!result.error.contains("another program"), what + "nobody is blamed: " + result.error.toStdString());
            if (swap == Swap::OtherInTheWait || swap == Swap::OtherBefore) {
                check(fs::exists(made) && read(made) == "theirs" && !fs::exists(was), what + "the other stick's file stays");
                check(!result.rolledBack && result.error.contains("Undo Last Save") && recordsOn(stick) > 0,
                      "the save does not claim to be undone, and the undo records stay");
                fs::remove_all(made.parent_path(), ec);
                moveStick(away, stick.root);
                undoPutsBack(stick, result);
                check(!moved || (fs::exists(was) && !fs::exists(made)), "and the moved file");
            } else {
                check(result.rolledBack && stick.before() && !fs::exists(made) && fs::exists(was) == moved,
                      what + "everything goes back");
            }
            fs::remove_all(away, ec);
        }
    }
    {
        // Its folder removed with the stick there is another program's change.
        const Stick stick("folder_removed");
        int asked = 0;
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                if (path != pathToUtf8(stick.db) || ++asked > 6) {
                    return false;
                }
                if (asked == 6) {
                    fs::remove_all(stick.db.parent_path());
                }
                return asked < 6;
            };
            const ChangeOutcome outcome = writes(stick.db, "db after");
            infrastructure::fileIsOpenForTesting() = nullptr;
            return outcome;
        })});
        check(asked >= 6 && result.error.contains("another program changed it while Seabass waited for it"),
              "a folder removed in a wait is named as a change: " + result.error.toStdString());
    }
    // The copy a large save works on, held at that moment.
    for (const bool changed : {false, true}) {
        const Stick stick("copy_held");
        std::unique_ptr<HeldAndChanged> other;
        std::uint64_t waited = infrastructure::openFileWaits();
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &ctx) {
            other = std::make_unique<HeldAndChanged>(stick.db, changed ? stick.db : fs::path(), 800ms, true);
            // Kept by the save: its finish hook still needs it.
            (void)sharedFormatWriteSession(ctx, "engine", pathToUtf8(stick.engine), 1000, "test");
            return ChangeOutcome::failure("refused on purpose");
        })});
        waited = infrastructure::openFileWaits() - waited;
        other.reset();
        check(waited > 0 && result.error.contains("refused on purpose") != changed,
              "a held m.db is waited for before it is copied: " + result.error.toStdString());
        check(read(stick.db) == (changed ? "theirs" : stick.dbBefore), "and m.db is as the other program left it");
    }
    // A batch of files renamed at its end waits for an open one as a single
    // replace does, and says what was in the way when it may not wait.
    for (const bool waits : {true, false}) {
        const Stick stick("batch_held");
        const fs::path first = stick.engine / "Artwork" / "a.jpg";
        const fs::path second = stick.engine / "Artwork" / "b.jpg";
        write(first, "old a");
        write(second, "old b");
        const OpenElsewhere other(second, waits ? 300ms : ForGood);
        std::optional<infrastructure::NeverWait> atOnce;
        if (!waits) {
            atOnce.emplace();
        }
        infrastructure::DeferredDurableWrites batch;
        check(batch.write(pathToUtf8(first), "new a") && batch.write(pathToUtf8(second), "new b"), "the batch is written");
        std::string error;
        check(batch.commit(error) == waits, "the batch lands once the file is let go: " + error);
        check(read(second) == (waits ? "new b" : "old b"), "the open file holds " + read(second));
        check(waits || error.contains("(another program has it open)"), "the error says why: " + error);
        check(waits || error.ends_with(". Close the program that has it open and save again."),
              "and what to do: " + error);
        check(waits || (error.find("((") == std::string::npos && error.find("))") == std::string::npos
                        && error.find("( ") == std::string::npos && error.find("Success") == std::string::npos),
              "in one pair of parentheses each: " + error);
        check(!fs::exists(pathToUtf8(second) + ".tmp-seabass-write"), "no temporary file is left");
    }
    // Changed by the other program meanwhile: closing it would not help.
    {
        const Stick stick("batch_changed");
        const fs::path cover = stick.engine / "Artwork" / "a.jpg";
        write(cover, "old a");
        infrastructure::DeferredDurableWrites batch;
        check(batch.write(pathToUtf8(cover), "new a"), "the batch is written");
        int asked = 0;
        infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
            if (path != pathToUtf8(cover) || ++asked > 6) {
                return false;
            }
            if (asked == 4) {
                write(cover, "theirs");
            }
            return true;
        };
        std::string error;
        check(!batch.commit(error) && read(cover) == "theirs", "a file changed meanwhile is not replaced: " + error);
        infrastructure::fileIsOpenForTesting() = nullptr;
        check(error.contains("another program changed it") && !error.contains("Close the program")
                  && error.ends_with(". Open the stick again to see what is on it now."),
              "and the error says what to do: " + error);
    }
    // Refused for another reason, there is no program to close.
    {
        const Stick stick("batch_refused");
        const fs::path folder = stick.engine / "Artwork" / "a.jpg";
        write(folder / "in it", "x");
        infrastructure::DeferredDurableWrites batch;
        check(batch.write(pathToUtf8(folder), "new a"), "the batch is written");
        std::string error;
        check(!batch.commit(error) && error.contains("could not write") && !error.contains("Close the program"),
              "a folder in the way is no open file: " + error);
        check(read(folder / "in it") == "x", "and stays");
    }
    // What counts as having waited for an open file: one that is held, and
    // one let go of before anybody looked; not a read that just fails.
    {
        const Stick stick("what_counts");
        const std::string db = pathToUtf8(stick.db);
        const auto counted = [&](const std::function<bool()> &attempt, bool works) {
            const std::uint64_t before = infrastructure::openFileWaits();
            check(infrastructure::readWhileOpen(db, attempt) == works, works ? "the read works" : "the read fails");
            return infrastructure::openFileWaits() - before;
        };
        check(counted([] { return false; }, false) == 0, "a read error is no wait");
        int tries = 0;
        check(counted([&] { return ++tries > 1; }, true) > 0, "a read that works the next time was one");
        int asked = 0;
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) { return path == db && ++asked < 3; };
        check(counted([] { return true; }, true) > 0, "a file held with no sharing is one");
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        const OpenElsewhere other(stick.db, 100ms);
        check(counted([&] { return !infrastructure::fileIsHeldOpen(db); }, true) > 0, "and so is one held open");
    }
    // Let go of as a read begins: what that read finds is what counts, not
    // what the file held while the other program still had it.
    {
        const Stick stick("let_go_as_read");
        bool asked = false;
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &) {
            if (!std::exchange(asked, true)) {
                write(stick.db, "theirs");
            }
            return false;
        };
        std::string found;
        check(infrastructure::readWhileOpen(pathToUtf8(stick.db), [&] {
            found = read(stick.db);
            return true;
        }), "the file is read");
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        check(asked && found == "theirs", "the read finds what the other program left: " + found);
    }
    // What a rollback, or an undo on a stick short of room, put back is
    // flushed onto the stick before the records that could put it right
    // are deleted (#523).
    {
        const std::string what = "a rollback is on the stick before its records go";
        const Stick stick("flushed_before_discard");
        const std::string stickRoot = pathToGenericUtf8(stick.root);
        bool changed = false;
        bool seen = false;
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &) {
            seen = seen || (changed && path.starts_with(stickRoot) && stick.before() && recordsOn(stick) > 0);
            return infrastructure::FilesystemFlush::Done;
        });
        const SaveLoopResult result = stick.save({change(stick.db, [&](SaveContext &) {
            (void)writes(stick.db, "db after");
            changed = true;
            return ChangeOutcome::failure("refused on purpose");
        })});
        infrastructure::setFilesystemFlushForTests({});
        check(result.rolledBack && stick.before() && recordsOn(stick) == 0,
              what + ": the save went back and kept no records: " + result.error.toStdString());
        check(seen, what + ": the stick was flushed with it put back and the records still there");
    }
    {
        // The undo's own record is the newest automatic one, which is never
        // released; an older save's is.
        const std::string what = "an undo on a stick short of room is on it before older records are released";
        const Stick stick("flushed_before_release");
        const auto saves = [&](const std::string &bytes) {
            const SaveLoopResult saved = stick.save({change(stick.db, [&, bytes](SaveContext &) { return writes(stick.db, bytes); })});
            check(saved.error.isEmpty() && !saved.backups.empty(), what + ": the save landed: " + saved.error.toStdString());
            // As the session does once a save has finished (onSaveFinished()).
            infrastructure::backup::clearSaveInProgress(infrastructure::backup::backupDirForStickRoot(pathToUtf8(stick.root)));
            return saved;
        };
        const SaveLoopResult older = saves("db older");
        std::this_thread::sleep_for(1100ms);  // records are named by the second
        const SaveLoopResult last = saves("db last");
        std::set<std::string> ofOlder;
        for (const UndoableBackup &backup : older.backups) {
            ofOlder.insert(backup.id.toStdString());
        }
        const auto olderThere = [&] {
            std::size_t there = 0;
            for (const application::BackupRecord &record :
                 infrastructure::backup::FilesystemBackupStore(pathToUtf8(stick.root / "Seabass" / "backups")).list()) {
                there += ofOlder.contains(record.id) ? 1 : 0;
            }
            return there == ofOlder.size();
        };
        const std::string stickRoot = pathToGenericUtf8(stick.root);
        bool seen = false;
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &) {
            seen = seen || (path.starts_with(stickRoot) && read(stick.db) == "db older" && olderThere());
            return infrastructure::FilesystemFlush::Done;
        });
        infrastructure::backup::StickSpace tight;
        tight.capacityBytes = std::uint64_t{64} << 30;
        tight.freeBytes = 1;
        SaveContext::setDefaultMeasuredSpaceForTesting(tight);
        const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(last.backups)});
        SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        infrastructure::setFilesystemFlushForTests({});
        check(undone.error.isEmpty() && read(stick.db) == "db older", what + ": the undo put it back: " + undone.error.toStdString());
        check(!olderThere() && undone.bytesReleased > 0, what + ": and released the older save's records");
        check(seen, what + ": the stick was flushed with it put back and those records still there");
    }

    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
