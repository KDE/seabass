// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"

#if defined(__APPLE__)
#include <sys/mount.h>
#endif
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_file_writer.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/work_counters.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <ios>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
// windows.h defines min and max as macros unless told not to; the list of
// written analysis files below uses std::min.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <pthread.h>
#if defined(__linux__)
#include <linux/magic.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

namespace
{

// NotOurs: what was written is no longer at its temporary name (#535).
// TempInTheWay: something that is not a file, or a link, is at the
// temporary name before Seabass writes there (#535 review S1, m1).
enum class Refused { No, FileOpen, FileChanged, FileMayBeChanged, NotOurs, TempInTheWay };

thread_local bool mayWait = true;
thread_local bool puttingBack = false;
thread_local DurableWriteObserver *writeObserver = nullptr;
thread_local Refused refused = Refused::No;
// Who has it open, where refused is FileOpen: a program by name only where
// Windows gave it (#520).
thread_local std::string refusedBy = "another program";
constexpr const char *NotOursReason = "another program changed what Seabass wrote before it was put in place";
// Where refused is TempInTheWay: the temporary name, as the user would
// remove it.
thread_local std::string inTheWayPath;
std::string tempInTheWayReason()
{
    return "something that is not Seabass's is at " + inTheWayPath
           + ", the name Seabass writes through first. Remove it, then save again";
}

// Whether the temporary name is free to write: nothing there, or a file
// (a temp left by a write cut short). A link, a folder or anything else is
// not Seabass's: a write would empty the file a link names, and what is
// there stays (#535 review S1, m1). The open does not follow a link either,
// where the system can tell it not to.
bool tempNameIsFree(const fs::path &temp)
{
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(longPathSafe(temp), ec);
    if (ec || !fs::exists(status) || fs::is_regular_file(status)) {
        return true;  // nothing there, or not to be looked at: the open says
    }
    refused = Refused::TempInTheWay;
    inTheWayPath = pathToUtf8(temp);
    return false;
}

FileFlushObserverForTests &fileFlushObserverForTests()
{
    static FileFlushObserverForTests observer;
    return observer;
}

void noteFileFlush(const fs::path &path)
{
    WorkCounters::instance().noteFileFlush();
    if (const FileFlushObserverForTests &observer = fileFlushObserverForTests()) {
        observer(pathToUtf8(path));
    }
}

DurableStepFailureForTests &durableStepFailureForTests()
{
    static DurableStepFailureForTests failure;
    return failure;
}

// See lastDurableWriteFailure(): set by the steps of writeFileDurably(),
// cleared by each writeAtomic().
thread_local std::error_code lastWriteFailure;

void noteWriteFailure(std::error_code error) noexcept
{
    if (error) {
        lastWriteFailure = error;
    }
}

// True, with errno set, where a test makes the step fail. Every way: the
// sweeps that pull a stick count the steps and fail each in turn (#380).
bool failsForTests(const fs::path &path, DurableStep step)
{
    const DurableStepFailureForTests &failure = durableStepFailureForTests();
    const int why = failure ? failure(pathToUtf8(path), step) : 0;
    if (why != 0) {
        errno = why;
    }
    return why != 0;
}

#if defined(_WIN32)

// The private halves take the fs::path: on Windows its c_str() is the
// wchar_t* the W calls want, on POSIX the char* open() wants. The public
// std::string paths are UTF-8 by the rule in utf8_path.hpp and are
// converted once, at the entry points below.
// `flush` false: written and closed, and left to the cache (a
// DeferredDurableWrites batch flushes it later, flushWrittenFile()).
bool writeFileDurably(const fs::path &path, const std::string &data, bool /*closeLaterAllowed*/, bool flush = true)
{
    HANDLE h = CreateFileW(longPathSafe(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        noteWriteFailure(std::error_code(static_cast<int>(GetLastError()), std::system_category()));
        return false;
    }
    DWORD written = 0;
    BOOL ok = FALSE;
    if (failsForTests(path, DurableStep::Write)) {
        noteWriteFailure(std::error_code(errno, std::generic_category()));
    } else {
        ok = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
        if (!ok) {
            noteWriteFailure(std::error_code(static_cast<int>(GetLastError()), std::system_category()));
        }
    }
    if (ok && written == data.size()) {
        if (flush && !FlushFileBuffers(h)) {
            noteWriteFailure(std::error_code(static_cast<int>(GetLastError()), std::system_category()));
            ok = FALSE;
        } else if (flush && failsForTests(path, DurableStep::Flush)) {
            noteWriteFailure(std::error_code(errno, std::generic_category()));
            ok = FALSE;
        }
    } else {
        ok = FALSE;
    }
    if (!CloseHandle(h)) {
        ok = FALSE;
    }
    return ok != 0;
}

// Flushes a file written earlier without a flush: where the filesystem as
// a whole cannot be flushed, a batch flushes its files one by one. Shared
// every way: a virus scanner or the search indexer may have it open, and a
// flush needs no file to itself.
bool flushWrittenFile(const fs::path &path, std::error_code &error)
{
    noteFileFlush(path);
    HANDLE h = CreateFileW(longPathSafe(path).c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
        return false;
    }
    BOOL ok = FlushFileBuffers(h);
    if (!ok) {
        error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
    if (failsForTests(path, DurableStep::Flush)) {
        error = std::error_code(errno, std::generic_category());
        ok = FALSE;
    }
    if (!CloseHandle(h) && ok) {
        error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
        ok = FALSE;
    }
    return ok != 0;
}

bool appendDurably(const fs::path &path, const std::string &data)
{
    // GENERIC_WRITE as well as FILE_APPEND_DATA: cutting a partial write
    // back (below) needs SetEndOfFile, which append-only access does not
    // allow. But GENERIC_WRITE includes FILE_WRITE_DATA, and requesting
    // that together with FILE_APPEND_DATA turns off the automatic
    // seek-to-end-of-file WriteFile otherwise does for an append-only
    // handle -- confirmed directly: two appends in the same process left
    // the SECOND entry's (shorter) line overwriting the START of the
    // FIRST entry's (longer) one, with the first entry's own tail left
    // dangling afterwards as a second, truncated "line". The append
    // offset is not automatic here, so it is made explicit instead.
    HANDLE h = CreateFileW(longPathSafe(path).c_str(), FILE_APPEND_DATA | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER before{};
    const BOOL haveSize = SetFilePointerEx(h, LARGE_INTEGER{}, &before, FILE_END);
    DWORD written = 0;
    BOOL ok = failsForTests(path, DurableStep::Write) ? FALSE
                                                      : WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    if (ok && written == data.size()) {
        ok = FlushFileBuffers(h) != 0 && !failsForTests(path, DurableStep::Flush);
    } else {
        ok = FALSE;
    }
    if (!ok && haveSize) {
        // Same reason as the POSIX side: half a line here becomes one
        // line glued to the next record. Best effort.
        LARGE_INTEGER move = before;
        if (SetFilePointerEx(h, move, nullptr, FILE_BEGIN) && SetEndOfFile(h)) {
            FlushFileBuffers(h);
        }
    }
    CloseHandle(h);
    return ok != 0;
}

#else

// `path` in the one spelling the closes are compared in.
std::string closeKey(const std::string &path)
{
    std::string key = pathToUtf8(pathFromUtf8(path).lexically_normal());
    while (key.size() > 1 && key.back() == '/') {
        key.pop_back();
    }
    return key;
}

}  // namespace

struct LateCloses::Told
{
    std::string root;             // closeKey(), empty for none
    std::set<std::string> files;  // closeKey()
    std::string folder;           // the root, or the first file's: tells the filesystem
    std::error_code error;
    std::string failed;

    bool concerns(const std::string &key) const
    {
        if (files.count(key) != 0) {
            return true;
        }
        return !root.empty() && key.compare(0, root.size(), root) == 0
            && (key.size() == root.size() || root.back() == '/' || key[root.size()] == '/');
    }
};

namespace
{

// The threads behind closeLater(). Made once and never destroyed: a
// descriptor still handed over when the process ends is closed by the
// kernel, and a static destructor that writes a file late cannot find the
// pool gone.
class DeferredCloses
{
public:
    static DeferredCloses &instance()
    {
        static DeferredCloses *const pool = new DeferredCloses;
        return *pool;
    }

    // Starts the threads, once. Called from main() (startDeferredCloses()),
    // on the thread that starts the process: a thread inherits its maker's
    // priority, and the first file handed over may come from an analysis
    // worker that runs lowered, whose priority no thread can give back.
    void start()
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        startLocked();
    }

    void add(int fd, const std::string &name)
    {
        std::unique_lock<std::mutex> guard(m_lock);
        startLocked();
        if (m_threads == 0) {
            // No thread could be started: closed here, as before.
            guard.unlock();
            closeNow(fd, name);
            return;
        }
        // A bound on the descriptors open at once: past it the writer
        // waits for a close, as it did before the pool.
        waitSliced(guard, m_room, "a writer waits for room to hand a file over: ", &name,
                   [this] { return m_queue.size() < MaxQueued; });
        m_queue.push_back({fd, name, closeKey(name)});
        m_work.notify_one();
    }

    void drain()
    {
        std::unique_lock<std::mutex> guard(m_lock);
        waitSliced(guard, m_idle, "a drain waits for every deferred close", nullptr,
                   [this] { return m_queue.empty() && m_busy == 0; });
    }

    // As drain(), for the files `told` is about.
    void drain(const LateCloses::Told &told)
    {
        std::unique_lock<std::mutex> guard(m_lock);
        waitSliced(guard, m_idle, "a drain waits for the deferred closes of ", &told.root, [&] {
            const auto concerned = [&told](const Closing &item) { return told.concerns(item.key); };
            return std::none_of(m_queue.begin(), m_queue.end(), concerned)
                && std::none_of(m_closing.begin(), m_closing.end(), concerned);
        });
    }

    // Closes the file here and now; a failure is counted, said, and told to
    // whom it concerns. Never retried: on Linux the descriptor is gone
    // whatever close() returned.
    void closeNow(int fd, const std::string &name)
    {
        std::function<int(const std::string &)> failure;
        {
            const std::lock_guard<std::mutex> guard(m_lock);
            failure = m_failure;
        }
        int error = ::close(fd) != 0 ? errno : 0;
        if (failure) {
            if (const int wanted = failure(name)) {
                error = wanted;
            }
        }
        if (error == 0) {
            return;
        }
        const std::error_code why(error, std::generic_category());
        WorkCounters::instance().noteFailedDeferredClose();
        std::cerr << "durable write: a deferred close failed (" << why.message() << ")\n";
        const std::string key = closeKey(name);
        const std::lock_guard<std::mutex> guard(m_lock);
        for (LateCloses::Told *told : m_told) {
            if (!told->error && told->concerns(key)) {
                told->error = why;
                told->failed = name;
            }
        }
    }

#if defined(__linux__)
    // Another writer's flush of the filesystem `folder` is on failed: told
    // to every writer with files there, as a close of theirs that failed is.
    // Not to `asker`, whose flush it was and who has the answer.
    void flushFailed(const std::string &folder, const std::error_code &why, const LateCloses::Told *asker = nullptr)
    {
        const std::string key = closeKey(folder);
        std::set<std::string> folders;
        {
            const std::lock_guard<std::mutex> guard(m_lock);
            for (const LateCloses::Told *told : m_told) {
                folders.insert(told->folder);
            }
        }
        // Without the lock: on a stick that hangs this can take long, and
        // every close and every writer would wait for it. A writer that
        // starts meanwhile lost nothing in this flush.
        std::set<std::string> there;
        struct stat of {};
        if (::stat(pathFromUtf8(folder).c_str(), &of) == 0) {
            for (const std::string &theirs : folders) {
                struct stat its {};
                if (!theirs.empty() && ::stat(pathFromUtf8(theirs).c_str(), &its) == 0 && its.st_dev == of.st_dev) {
                    there.insert(theirs);
                }
            }
        }
        const std::lock_guard<std::mutex> guard(m_lock);
        for (LateCloses::Told *told : m_told) {
            if (told != asker && !told->error && (told->concerns(key) || there.count(told->folder) != 0)) {
                told->error = why;
                told->failed = folder;
            }
        }
    }
#endif

    void tell(LateCloses::Told *told)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_told.push_back(told);
    }

    void tellNoMore(LateCloses::Told *told)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_told.erase(std::remove(m_told.begin(), m_told.end(), told), m_told.end());
    }

    void add(LateCloses::Told &told, const std::string &file)
    {
        const std::string key = closeKey(file);
        const std::lock_guard<std::mutex> guard(m_lock);
        told.files.insert(key);
        if (told.folder.empty()) {
            told.folder = pathToUtf8(pathFromUtf8(key).parent_path());
        }
    }

    std::pair<std::error_code, std::string> failureOf(const LateCloses::Told &told)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        return {told.error, told.failed};
    }

    std::size_t pending()
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        return m_queue.size() + m_busy;
    }

    void setDelay(unsigned milliseconds) { m_delayMs.store(milliseconds); }
    void setSlice(unsigned milliseconds) { m_sliceMs.store(std::max(1u, milliseconds)); }
    void setFailure(std::function<int(const std::string &)> failure)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_failure = std::move(failure);
    }
    void setObserver(std::function<void(const std::string &)> observer)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_observer = std::move(observer);
    }

private:
    // Eight closes sleeping at once take a FAT stick's import from one
    // close's sleep per file to an eighth of it, and more threads gain
    // little: the writes between the closes then take the time.
    static constexpr unsigned Threads = 8;
    static constexpr std::size_t MaxQueued = 64;

    // The wait, in slices: a wait that does not end says so every slice, with
    // the files that are being closed and the first ones queued. No timeout:
    // the wait itself is what it was.
    template <class Predicate>
    void waitSliced(std::unique_lock<std::mutex> &guard, std::condition_variable &cv, const char *what,
                    const std::string *name, Predicate predicate)
    {
        unsigned slices = 0;
        while (!cv.wait_for(guard, std::chrono::milliseconds(m_sliceMs.load()), predicate)) {
            ++slices;
            // Put together under the lock, said without it: a stderr that
            // blocks (a CI log nobody reads) must not stop the close threads.
            std::string text = std::string("durable write: ") + what + (name ? *name : std::string()) + ", still waiting after "
                               + std::to_string(slices * m_sliceMs.load()) + " ms; queue " + std::to_string(m_queue.size())
                               + ", closing " + std::to_string(m_busy) + "; closing now:";
            for (const Closing &closing : m_closing) {
                text += " " + closing.name;
            }
            text += "; queued first:";
            std::size_t shown = 0;
            for (const Closing &item : m_queue) {
                if (shown++ == 3) {
                    break;
                }
                text += " " + item.name;
            }
            const auto observer = m_observer;
            guard.unlock();
            if (observer) {
                observer(text);
            } else {
                std::cerr << text << "\n";
            }
            guard.lock();
        }
    }

    void startLocked()
    {
        if (m_started) {
            return;
        }
        m_started = true;
#if defined(__linux__)
        // Started late, by a thread below the process's priority: every
        // close of the run waits behind that thread's work. Said once (this
        // runs once), so a main() that forgot startDeferredCloses() shows.
        errno = 0;
        const int process = ::getpriority(PRIO_PROCESS, static_cast<id_t>(::getpid()));
        const int caller = ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)));
        if (errno == 0 && caller > process) {
            std::cerr << "durable write: the threads that close files later were started by a thread at nice "
                      << caller << ", below the process's " << process
                      << ", and keep that priority; call startDeferredCloses() from main()\n";
        }
#endif
        for (unsigned i = 0; i < Threads; ++i) {
            try {
                std::thread([this] { run(); }).detach();
                ++m_threads;
            } catch (...) {
                break;
            }
        }
    }

    void run()
    {
#if defined(__linux__)
        // Named, so a test (and a look at the threads) can find them.
        ::pthread_setname_np(::pthread_self(), "seabass-close");
#endif
        for (;;) {
            std::list<Closing>::iterator closing;
            {
                std::unique_lock<std::mutex> guard(m_lock);
                m_work.wait(guard, [this] { return !m_queue.empty(); });
                m_closing.push_back(std::move(m_queue.front()));
                closing = std::prev(m_closing.end());
                m_queue.pop_front();
                ++m_busy;
                m_room.notify_one();
            }
            if (const unsigned delay = m_delayMs.load(); delay > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            }
            // Most files were flushed before they came here, so what
            // close() says about the data has been said by fsync() already.
            // A file of a DeferredDurableWrites batch, a restore or an
            // import was not: those flush after their closes are done, and
            // fail if one of them failed (LateCloses). The item is this
            // thread's alone until it is erased below.
            closeNow(closing->fd, closing->name);
            {
                const std::lock_guard<std::mutex> guard(m_lock);
                m_closing.erase(closing);
                --m_busy;
                // Each time: a wait may be for some of the files only.
                m_idle.notify_all();
            }
        }
    }

    std::mutex m_lock;
    std::condition_variable m_work;
    std::condition_variable m_room;
    std::condition_variable m_idle;
    struct Closing
    {
        int fd;
        std::string name;
        std::string key;  // closeKey(name)
    };
    std::deque<Closing> m_queue;
    std::list<Closing> m_closing;  // the files the close threads are on
    std::vector<LateCloses::Told *> m_told;
    std::function<int(const std::string &)> m_failure;
    std::function<void(const std::string &)> m_observer;
    std::atomic<unsigned> m_sliceMs{5000};
    std::size_t m_busy = 0;
    unsigned m_threads = 0;
    bool m_started = false;
    std::atomic<unsigned> m_delayMs{0};
};

// What a file's close must not be deferred for, by its name or its first
// bytes: an SQLite database and its journals. A close drops this process's
// POSIX locks on the file from every descriptor, SQLite's own included, so
// a late close of a database Seabass has open again would unlock it under
// SQLite's feet.
bool mayCloseLater(const std::string &name, std::string_view firstBytes)
{
    static constexpr std::string_view SqliteHeader("SQLite format 3\0", 16);
    if (firstBytes.substr(0, SqliteHeader.size()) == SqliteHeader) {
        return false;
    }
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const std::string_view end : {std::string_view(".db"), std::string_view(".db3"), std::string_view(".sqlite"),
                                       std::string_view(".sqlite3"), std::string_view("-journal"),
                                       std::string_view("-wal"), std::string_view("-shm")}) {
        if (lower.size() >= end.size() && std::string_view(lower).substr(lower.size() - end.size()) == end) {
            return false;
        }
    }
    return true;
}

// `flush` false: written and handed on to be closed, and left to the cache
// (a DeferredDurableWrites batch flushes it later, with the filesystem).
bool writeFileDurably(const fs::path &path, const std::string &data, bool closeLaterAllowed, bool flush = true)
{
    // Never through a link put at the temporary name between the look in
    // tempNameIsFree() and here: it would empty the file it names.
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        const int why = errno;
        if (why == ELOOP || why == EISDIR) {
            refused = Refused::TempInTheWay;
            inTheWayPath = pathToUtf8(path);
        }
        noteWriteFailure(std::error_code(why, std::generic_category()));
        return false;
    }
    const char *p = data.data();
    size_t remaining = data.size();
    bool ok = true;
    while (remaining > 0) {
        const ssize_t n = failsForTests(path, DurableStep::Write) ? -1 : ::write(fd, p, remaining);
        if (n <= 0) {
            const int why = n < 0 ? errno : 0;
            noteDeviceWriteError(path, std::error_code(why, std::generic_category()));
            noteWriteFailure(std::error_code(why, std::generic_category()));
            ok = false;
            break;
        }
        p += n;
        remaining -= static_cast<size_t>(n);
    }
    if (ok && flush) {
#if defined(__APPLE__)
        // fsync() on macOS does not flush the drive's write cache;
        // F_FULLFSYNC does. Fall back to fsync where a filesystem
        // rejects it.
        ok = ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
        ok = ::fsync(fd) == 0;
#endif
        int why = ok ? 0 : errno;
        if (failsForTests(path, DurableStep::Flush)) {
            why = errno;
            ok = false;
        }
        noteDeviceWriteError(path, std::error_code(why, std::generic_category()));
        noteWriteFailure(std::error_code(why, std::generic_category()));
    }
    if (ok && closeLaterAllowed) {
        DeferredCloses::instance().add(fd, pathToUtf8(path));
    } else {
        ::close(fd);
    }
    return ok;
}

// Flushes a file written earlier without a flush: for a batch whose
// filesystem could not be flushed as a whole, and on Linux once per
// filesystem after syncfs(), for the device's write cache.
bool flushWrittenFile(const fs::path &path, std::error_code &error)
{
    noteFileFlush(path);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        error = std::error_code(errno, std::generic_category());
        return false;
    }
#if defined(__APPLE__)
    bool ok = ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
    bool ok = ::fsync(fd) == 0;
#endif
    if (!ok) {
        error = std::error_code(errno, std::generic_category());
    }
    if (failsForTests(path, DurableStep::Flush)) {
        error = std::error_code(errno, std::generic_category());
        ok = false;
    }
    noteDeviceWriteError(path, error);
    if (::close(fd) != 0 && ok) {
        error = std::error_code(errno, std::generic_category());
        ok = false;
    }
    return ok;
}

bool appendDurably(const fs::path &path, const std::string &data)
{
    // O_APPEND, so every write goes to the current end of the file even
    // with another process appending to the same manifest -- the
    // property the plain ofstream had and the reason this is an append
    // rather than a rewrite.
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        return false;
    }
    // Where the file ended before this call. A write that stops halfway
    // (the full stick this is guarding against) otherwise leaves a line
    // with no newline on it, and the NEXT append lands on the same line:
    // one record swallowing another, with the parser taking the first
    // filePath it finds in the merged text. Cut back to here instead, so
    // a failed append leaves the file exactly as it was.
    const off_t before = ::lseek(fd, 0, SEEK_END);
    const char *p = data.data();
    size_t remaining = data.size();
    bool ok = true;
    while (remaining > 0) {
        const ssize_t n = failsForTests(path, DurableStep::Write) ? -1 : ::write(fd, p, remaining);
        if (n <= 0) {
            const int why = n < 0 ? errno : 0;
            noteDeviceWriteError(path, std::error_code(why, std::generic_category()));
            ok = false;
            break;
        }
        p += n;
        remaining -= static_cast<size_t>(n);
    }
    if (!ok && before >= 0) {
        // Best effort by necessity: if this fails too there is nothing
        // further to try, and the caller is already being told the
        // append did not happen.
        if (::ftruncate(fd, before) == 0) {
#if defined(__APPLE__)
            if (::fcntl(fd, F_FULLFSYNC) != 0) {
                ::fsync(fd);
            }
#else
            ::fsync(fd);
#endif
        }
    }
    if (ok) {
#if defined(__APPLE__)
        ok = ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
        ok = ::fsync(fd) == 0;
#endif
        int why = ok ? 0 : errno;
        if (failsForTests(path, DurableStep::Flush)) {
            why = errno;
            ok = false;
        }
        noteDeviceWriteError(path, std::error_code(why, std::generic_category()));
    }
    ::close(fd);
    return ok;
}

#endif

DirectorySyncFailureForTests &directorySyncFailureForTests()
{
    static DirectorySyncFailureForTests failure;
    return failure;
}

std::error_code injectedDirectorySyncFailure(const std::string &filePath)
{
    const DirectorySyncFailureForTests &failure = directorySyncFailureForTests();
    if (!failure) {
        return {};
    }
    return failure(pathToUtf8(pathFromUtf8(filePath).parent_path()));
}

FolderFlushForTests &folderFlushForTests()
{
    static FolderFlushForTests flush;
    return flush;
}

#if defined(__linux__)

// Whether the open folder is on FAT. Yes when the system does not say: the
// flush that follows from it does no harm elsewhere.
bool isOnFat(int dirFd, const std::string &folder)
{
    if (const FolderFlushForTests &standIn = folderFlushForTests(); standIn && standIn(FolderFlushStep::IsFat, folder) != 0) {
        return true;
    }
    struct statfs about {};
    return ::fstatfs(dirFd, &about) != 0 || about.f_type == MSDOS_SUPER_MAGIC;
}

#endif

#if !defined(_WIN32)

// What a flush that answered `answer` failed with, 0 for nothing.
int failureOfFlush(int answer, FolderFlushStep step, const std::string &folder)
{
    const int error = answer != 0 ? errno : 0;
    const FolderFlushForTests &standIn = folderFlushForTests();
    const int wanted = standIn ? standIn(step, folder) : 0;
    return error != 0 ? error : wanted;
}

// Some filesystems take no flush of a folder and say so with these. That is
// no lost write: nothing is known of one, as where nobody asks (#532).
bool meansFoldersAreNotFlushedHere(int error)
{
    return error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP;
}

#endif

thread_local const WaitForOpenFiles *waitForOpenFiles = nullptr;
thread_local OpenFileWaitWatcher *waitWatcher = nullptr;

// The last try was not made because the target could not be looked at.
thread_local bool couldNotLook = false;
// Whether tryWhileOpen() gave up right after its attempt failed, rather
// than refusing before it tried: only then is the attempt's error the
// reason it gave up (#416).
thread_local bool endedOnFailedAttempt = false;
thread_local std::uint64_t waits = 0;

}  // namespace

// One wait under a WaitForOpenFiles, if there is one.
struct OpenFilesWait
{
    const WaitForOpenFiles *policy = waitForOpenFiles;
    bool asked = false;
    bool wentOn = false;  // told to go on at a try of this wait

    bool goesOn(const std::string &path)
    {
        asked = policy != nullptr;
        const bool on = asked && policy->m_keepWaiting(path);
        wentOn = wentOn || on;
        return on;
    }
    ~OpenFilesWait()
    {
        if (asked) {
            policy->m_over();
        }
    }
};

namespace
{

// One wait as the thread's OpenFileWaitWatcher sees it, if there is one.
struct WatchedWait
{
    OpenFileWaitWatcher *watcher = nullptr;
    bool done = false;

    void begin(const std::vector<fs::path> &files)
    {
        if (watcher || !waitWatcher) {
            return;
        }
        std::vector<std::string> names;
        for (const fs::path &file : files) {
            names.push_back(pathToUtf8(file));
        }
        waitWatcher->begins(names);
        watcher = waitWatcher;
    }
    bool changed(bool seen) { return (watcher && watcher->changed(seen)) || seen; }
    bool mayTry() const { return !watcher || watcher->mayTry(); }
    // With nobody to ask, a file whose folder is gone was on a stick that went.
    bool stickIsThere(const fs::path &file) const
    {
        std::error_code ec;
        return watcher ? watcher->stickIsThere() : fs::exists(longPathSafe(file.parent_path()), ec);
    }
    ~WatchedWait()
    {
        if (watcher) {
            watcher->ends(done);
        }
    }
};

// What tells whether the file was written while a replace waited.
struct FileLook
{
    std::uintmax_t size = 0;
    fs::file_time_type modified{};
    bool looked = true;  // false when even whether it is there cannot be told
    bool operator==(const FileLook &) const = default;

    static FileLook at(const fs::path &file)
    {
        std::error_code ec;
        FileLook look;
        const fs::path full = longPathSafe(file);
        look.size = fs::file_size(full, ec);
        std::error_code timeEc;
        look.modified = lastWriteTime(full, timeEc);
        look.looked = !(ec || timeEc) || !lookAt(file).cannotTell();
        return look;
    }
};

// `attempt`, again while it fails and one of `files` is open. `stillFine`,
// if given, is asked before every try but the first, `mayTry` before every
// one. A question may be put off by a file the attempt does not touch, a
// database's log: those are `alsoAsked`, and waited for as `files` are.
bool tryWhileOpen(const std::vector<fs::path> &files, const std::function<bool()> &attempt, bool wait,
                  const std::function<bool()> &stillFine = {}, const std::function<MayReplace()> &mayTry = {},
                  const std::vector<fs::path> &alsoAsked = {})
{
    refused = Refused::No;
    couldNotLook = false;
    endedOnFailedAttempt = false;
    OpenFilesWait longer;
    WatchedWait watched;
    const auto foundChanged = [&files] {
        const bool maybe = waitWatcher && waitWatcher->onlyMayHaveChanged(pathToUtf8(files.front()));
        return maybe ? Refused::FileMayBeChanged : Refused::FileChanged;
    };
    // A test's open file is refused here: elsewhere than on Windows the
    // attempt would work.
    const auto openForTesting = [&files] {
        const auto &hook = fileIsOpenForTesting();
        return hook && std::any_of(files.begin(), files.end(), [&](const fs::path &file) { return hook(pathToUtf8(file)); });
    };
    const auto differs = [&stillFine] { return stillFine && !stillFine(); };
    const auto deadline = std::chrono::steady_clock::now() + ReplaceRetryFor;
    auto pause = std::chrono::milliseconds(10);
    bool wasOpen = false;
    bool uncounted = false;  // a failed try no open file was seen for
    for (bool first = true;; first = false) {
        if (!first) {
            // A stick that went is nobody's change. Looked at again once it
            // is there: it may have come back after the first look.
            const bool differed = differs();
            const bool went = differed && !watched.stickIsThere(files.front());
            const bool changed = watched.changed(differed && !went && differs());
            if (changed || went) {
                refused = changed ? foundChanged() : Refused::No;
                endedOnFailedAttempt = false;
                return false;
            }
        }
        const MayReplace may = mayTry ? mayTry() : MayReplace::Yes;
        couldNotLook = may == MayReplace::CannotTell;
        if (may == MayReplace::Changed) {
            refused = foundChanged();
            endedOnFailedAttempt = false;
            return false;
        }
        const bool tries = may == MayReplace::Yes && !openForTesting() && watched.mayTry();
        endedOnFailedAttempt = tries;
        if (tries && attempt()) {
            endedOnFailedAttempt = false;
            refused = Refused::No;
            watched.done = true;
            // It worked the next time, so something was in the way: a file
            // let go of before it was looked at counts as well.
            waits += uncounted ? 1 : 0;
            return true;
        }
        if (refused == Refused::NotOurs) {
            // Something else is at the temporary name: no later try changes that.
            return false;
        }
        watched.begin(files);
        const auto held = [](const fs::path &file) { return fileIsHeldOpen(pathToUtf8(file)); };
        // The one the wait is named after.
        fs::path waitsFor = files.front();
        bool isOpen = std::any_of(files.begin(), files.end(), held);
        if (!isOpen) {
            const auto other = std::find_if(alsoAsked.begin(), alsoAsked.end(), held);
            isOpen = other != alsoAsked.end();
            waitsFor = isOpen ? *other : waitsFor;
        }
        waits += isOpen ? 1 : 0;
        uncounted = uncounted || !isOpen;
        refusedBy = isOpen && asksWhoHasOpen(pathToUtf8(waitsFor)) ? holderName(whoHasOpen(pathToUtf8(waitsFor))) : "another program";
        if (!isOpen && !wasOpen && !first) {
            refused = Refused::No;
            return false;  // failed twice with the file free: something else
        }
        wasOpen = isOpen;
        refused = isOpen ? Refused::FileOpen : Refused::No;
        if (!wait || !mayWait) {
            return false;
        }
        if (!isOpen) {
            continue;  // let go just now, or never the reason: once more
        }
        // Told to stop during this wait (Cancel, Seabass quits, the stick
        // went), it ends here. One that was told so before it began keeps its
        // ReplaceRetryFor: a cancelled save still commits what landed, and a
        // virus scanner's short hold then must not send it all back. So does
        // putting back: giving up leaves the stick half put back.
        const bool goesOn = longer.goesOn(pathToUtf8(waitsFor));
        const bool stoppedMeanwhile = longer.wentOn && !puttingBack;
        if (!goesOn && (stoppedMeanwhile || std::chrono::steady_clock::now() >= deadline)) {
            return false;
        }
        std::this_thread::sleep_for(pause);
        pause = std::min(pause * 2, std::chrono::milliseconds(200));
    }
}

// Whether another program is known to have `file` open now. Not by the one
// look of a HeldOpenQuestion: that answer stays after the program let go.
bool heldByOthers(const std::string &file)
{
    if (!asksWhoHasOpen(file)) {
        return openWithoutSharingRefused(file);
    }
    const FileHolders holders = whoHasOpen(file);
    return holders.answer == FileHolders::Answer::Others && !holders.byOneLook;
}

// Whether `target` is as it was when this was made, by its size and time: for
// a wait nobody else says that of. One that can no longer be looked at is not
// known to be changed, and not replaced or removed either (#418).
//
// Who has it is asked before the look: on FAT and exFAT under Windows what a
// program wrote moves the time only as it lets go, so a look while it has the
// file says nothing of what the next try goes over (#577). While it has it
// nothing is tried. Where that can't be told, it is tried as before.
class NotWrittenSince
{
public:
    explicit NotWrittenSince(fs::path target) : m_target(std::move(target)), m_before(FileLook::at(m_target)) {}
    bool stillFine()
    {
        m_othersHaveIt = heldByOthers(pathToUtf8(m_target));
        const FileLook now = FileLook::at(m_target);
        m_cannotTell = now.looked != m_before.looked;
        return m_cannotTell || now == m_before;
    }
    bool cannotTell() const { return m_cannotTell; }
    // Why the next try is not to be made, if it is not.
    std::error_code inTheWay() const
    {
        return m_cannotTell     ? std::make_error_code(std::errc::io_error)
               : m_othersHaveIt ? std::make_error_code(std::errc::device_or_resource_busy)
                                : std::error_code();
    }

private:
    fs::path m_target;
    FileLook m_before;
    bool m_cannotTell = false;
    bool m_othersHaveIt = false;
};

// The database `file` is of, and its logs, where `file` is one of them or a
// `-shm`. mayReplace() and mayRemove() look at all of them, whichever it is
// about, so a wait has to ask about all of them as well. Empty for any other.
std::vector<fs::path> databaseAndLogsOf(const std::string &file)
{
    std::string database = file;
    for (const std::string_view suffix : {std::string_view("-wal"), std::string_view("-journal"), std::string_view("-shm")}) {
        if (database.ends_with(suffix)) {
            database.resize(database.size() - suffix.size());
            break;
        }
    }
    if (database.size() == file.size() && !file.ends_with(".db")) {
        return {};
    }
    return {pathFromUtf8(database), pathFromUtf8(database + "-wal"), pathFromUtf8(database + "-journal")};
}

// Renames `from`, written with `size` bytes, over `target`. `from` may be the
// open one too: a virus scanner looks at a file that has just been written.
// Refused as NotOurs where `from` is no longer that file (#535).
bool replaceFile(const fs::path &from, const fs::path &target, std::uint64_t size, WhenOpen whenOpen,
                 const std::function<MayReplace()> &mayReplace, std::error_code *error = nullptr)
{
    // `mayReplace` alone says whether the target changed meanwhile: a time
    // that moved on the same bytes is no change to it (#271).
    NotWrittenSince since(target);
    std::function<bool()> stillFine;
    if (!mayReplace) {
        stillFine = [&] { return since.stillFine(); };
    }
    const std::vector<fs::path> logs = mayReplace ? databaseAndLogsOf(pathToUtf8(target)) : std::vector<fs::path>{};
    const bool replaced = tryWhileOpen(
        {target, from},
        [&] {
            std::error_code ec = since.inTheWay();
            if (!ec && !isStillAsWritten(longPathSafe(from), size, ec)) {
                // Before every try, as a wait for an open file can last
                // seconds: a folder or a link at the temporary name would
                // take the file's place. One that cannot be looked at is
                // tried again as a failed rename is.
                if (!ec) {
                    refused = Refused::NotOurs;
                    if (error) {
                        *error = {};
                    }
                    return false;
                }
            } else if (!ec) {
                // The prefix only here, at the system call: the names the wait
                // watches and the test hooks answer to stay as they were given.
                fs::rename(longPathSafe(from), longPathSafe(target), ec);
            }
            if (error) {
                *error = ec;
            }
            return !ec;
        },
        whenOpen != WhenOpen::Fail, stillFine, mayReplace, logs);
    couldNotLook = couldNotLook || (since.cannotTell() && !replaced);
    if (error && !endedOnFailedAttempt) {
        // Refused before the last try: an earlier try's error is not why.
        *error = {};
    }
    return replaced;
}

}  // namespace

void setDirectorySyncFailureForTests(DirectorySyncFailureForTests failure)
{
    directorySyncFailureForTests() = std::move(failure);
}

void setFolderFlushForTests(FolderFlushForTests flush)
{
    folderFlushForTests() = std::move(flush);
}

WaitForOpenFiles::WaitForOpenFiles(std::function<bool(const std::string &path)> keepWaiting, std::function<void()> over)
    : m_keepWaiting(std::move(keepWaiting)), m_over(std::move(over)), m_outer(waitForOpenFiles)
{
    waitForOpenFiles = this;
}

WaitForOpenFiles::~WaitForOpenFiles()
{
    waitForOpenFiles = m_outer;
}

OpenFileWaitWatcher::OpenFileWaitWatcher() : m_outer(std::exchange(waitWatcher, this)) {}

OpenFileWaitWatcher::~OpenFileWaitWatcher()
{
    waitWatcher = m_outer;
}

void noteChangedByAnother(const std::vector<std::string> &files)
{
    refused = Refused::FileChanged;
    couldNotLook = false;
    if (waitWatcher) {
        waitWatcher->begins(files);
        (void)waitWatcher->changed(true);
        waitWatcher->ends(false);
    }
}

void noteOlderLogStayed(const std::string &log, bool sure)
{
    if (waitWatcher) {
        waitWatcher->olderLogStayed(log, sure);
    }
}

bool knownChangedByAnother(const std::string &file)
{
    return waitWatcher && waitWatcher->changedByAnother(file);
}

NeverWait::NeverWait() : m_outer(std::exchange(mayWait, false)) {}

NeverWait::~NeverWait()
{
    mayWait = m_outer;
}

void neverWaitOnThisThread()
{
    mayWait = false;
}

bool mayWaitOnThisThread()
{
    return mayWait;
}

bool fileIsHeldOpen(const std::string &path, std::optional<FileHolders> *told)
{
    if (const auto &hook = fileIsOpenForTesting(); hook && hook(path)) {
        return true;
    }
    // A library file is asked about instead (#520): this is asked from loops,
    // and the open shared with nobody would keep the program that owns the
    // library from opening it in that instant, every time round.
    if (asksWhoHasOpen(path)) {
        return fileIsHeldOpenByAnswer(path, told);
    }
    return openWithoutSharingRefused(path);
}

bool retryWhileOpen(const std::string &path, const std::function<bool()> &attempt, const std::vector<fs::path> &alsoAsked)
{
    const auto askOwnPlayer = [&path] {
        if (letGoOfFile()) {
            letGoOfFile()(path);
        }
        return true;
    };
    askOwnPlayer();
    return tryWhileOpen({pathFromUtf8(path)}, attempt, true, askOwnPlayer, {}, alsoAsked);
}

bool removeWhileOpen(const std::string &path, std::string &failure, const std::function<MayReplace()> &mayRemove)
{
    const auto askOwnPlayer = [&path] {
        if (letGoOfFile()) {
            letGoOfFile()(path);
        }
    };
    askOwnPlayer();
    const fs::path file = pathFromUtf8(path);
    NotWrittenSince since(file);
    const std::vector<fs::path> logs = mayRemove ? databaseAndLogsOf(path) : std::vector<fs::path>{};
    const bool removed = tryWhileOpen(
        {file},
        [&] {
            if (const std::error_code ec = since.inTheWay()) {
                failure = ec.message();
                return false;
            }
            return removeEntry(file, failure);
        },
        true,
        [&] {
            askOwnPlayer();
            // One that is not there was not written: its stick may have gone,
            // and is waited for. Back, it is compared with the first look.
            return mayRemove || since.stillFine() || lookAt(file).notThere();
        },
        mayRemove, logs);
    couldNotLook = couldNotLook || (since.cannotTell() && !removed);
    return removed;
}

bool readWhileOpen(const std::string &path, const std::function<bool()> &attempt)
{
    // The attempt is made even for a file a test holds, as on Windows,
    // where the copy only fails after what the attempt looked at first.
    // Held or not is what it was when the attempt began: asked after it, a
    // file let go of in between would pass with what was read before.
    const auto read = [&] {
        const bool held = unreadableForTesting(path);
        waits += held ? 1 : 0;
        return attempt() && !held;
    };
    const std::uint64_t before = waits;
    if (read()) {
        return true;
    }
    waits += waits == before && fileIsHeldOpen(path) ? 1 : 0;
    const bool done = retryWhileOpen(path, read);
    // Let go of between the read and the look: it worked the next time, so
    // something was in the way. A plain read error is no wait.
    waits += done && waits == before ? 1 : 0;
    return done;
}

std::string damageReading(const std::string &path)
{
    const auto held = [&path] {
        return fileIsHeldOpen(path) || unreadableForTesting(path);
    };
    const fs::path file = longPathSafe(pathFromUtf8(path));
    std::error_code ec;
    if (held() || !fs::is_regular_file(file, ec) || ec) {
        return {};
    }
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return {};
    }
#if defined(_WIN32)
    // The stream gives no reason that tells damage from a refusal.
    HANDLE h =
        CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return isDamageError(error) ? "it does not open (" + std::system_category().message(static_cast<int>(error)) + ")" : std::string();
    }
    CloseHandle(h);
#endif
    errno = 0;
    std::ifstream in(file, std::ios::binary);
    if (!in.is_open()) {
        const int error = errno;
        bool damage = error == EIO || error == EBADMSG;
#if defined(EUCLEAN)
        damage = damage || error == EUCLEAN;
#endif
        return damage ? "it does not open (" + std::generic_category().message(error) + ")" : std::string();
    }
    std::optional<std::size_t> stopAt;
    if (const auto &hook = readStopsAtForTesting()) {
        stopAt = hook(path);
    }
    // Counted against the size: a read that stops at a bad sector can leave
    // the stream as the end of the file does (readWholeFile()).
    std::string buffer(std::size_t{1} << 20, '\0');
    std::uintmax_t came = 0;
    while (came < size && in) {
        in.read(buffer.data(), static_cast<std::streamsize>(std::min<std::uintmax_t>(buffer.size(), size - came)));
        came += static_cast<std::uintmax_t>(in.gcount());
    }
    if (stopAt) {
        came = std::min<std::uintmax_t>(came, *stopAt);
    }
    // Closed before held() looks: on Windows that look opens the file shared
    // with nobody, which our own open stream would refuse.
    in.close();
    if (came == size || fs::file_size(file, ec) != size || ec || held()) {
        return {};
    }
    return std::to_string(came) + " of its " + std::to_string(size) + " bytes came";
}

namespace
{
struct DeviceWriteErrorWatches
{
    std::mutex lock;
    std::vector<DeviceWriteErrorWatch *> all;
};

DeviceWriteErrorWatches &deviceWriteErrorWatches()
{
    static DeviceWriteErrorWatches watches;
    return watches;
}
}  // namespace

DeviceWriteErrorWatch::DeviceWriteErrorWatch(std::string folder) : m_prefix(std::move(folder))
{
    if (!m_prefix.empty() && m_prefix.back() != '/') {
        m_prefix += '/';
    }
    DeviceWriteErrorWatches &watches = deviceWriteErrorWatches();
    const std::lock_guard<std::mutex> guard(watches.lock);
    watches.all.push_back(this);
}

DeviceWriteErrorWatch::~DeviceWriteErrorWatch()
{
    DeviceWriteErrorWatches &watches = deviceWriteErrorWatches();
    const std::lock_guard<std::mutex> guard(watches.lock);
    std::erase(watches.all, this);
}

void noteDeviceWriteError(const fs::path &path, const std::error_code &error) noexcept
{
    if (error != std::errc::io_error) {
        return;
    }
    try {
        const std::string file = pathToUtf8(path);
        DeviceWriteErrorWatches &watches = deviceWriteErrorWatches();
        const std::lock_guard<std::mutex> guard(watches.lock);
        for (DeviceWriteErrorWatch *watch : watches.all) {
            watch->m_count += watch->covers(file) ? 1 : 0;
        }
    } catch (...) {
        // Not counted; the write itself still says that it failed.
    }
}

void noteLostFlush(const fs::path &path, const std::error_code &error) noexcept
{
    noteDeviceWriteError(path, error);
    if (error != std::errc::io_error && !meansNoRoom(error)) {
        return;  // a folder that cannot be flushed at all is not one that was not taken
    }
    try {
        const std::string file = pathToUtf8(path);
        DeviceWriteErrorWatches &watches = deviceWriteErrorWatches();
        const std::lock_guard<std::mutex> guard(watches.lock);
        for (DeviceWriteErrorWatch *watch : watches.all) {
            if (watch->covers(file)) {
                ++watch->m_lostFlushes;
                watch->m_lostForRoom = watch->m_lostForRoom || meansNoRoom(error);
            }
        }
    } catch (...) {
        // Not counted; the flush itself still answers that it failed.
    }
}

bool DeviceWriteErrorWatch::covers(const std::string &file) const
{
    return !m_prefix.empty() && file.rfind(m_prefix, 0) == 0;
}

void noteDurableWriteLanded(const std::string &path) noexcept
{
    try {
        DeviceWriteErrorWatches &watches = deviceWriteErrorWatches();
        const std::lock_guard<std::mutex> guard(watches.lock);
        for (DeviceWriteErrorWatch *watch : watches.all) {
            watch->m_landed += watch->covers(path) ? 1 : 0;
        }
    } catch (...) {
        // Not counted: the stick is let go a save later.
    }
}

std::uint64_t openFileWaits()
{
    return waits;
}

PuttingBack::PuttingBack() : m_outer(std::exchange(puttingBack, true)) {}

ObservedDurableWrites::ObservedDurableWrites(DurableWriteObserver *observer)
    : m_outer(std::exchange(writeObserver, observer))
{
}

ObservedDurableWrites::~ObservedDurableWrites()
{
    writeObserver = m_outer;
}

PuttingBack::~PuttingBack()
{
    puttingBack = m_outer;
}

bool puttingBackOnThisThread()
{
    return puttingBack;
}

std::function<void(const std::string &path)> &letGoOfFile()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

bool lastReplaceFoundFileOpen()
{
    return refused != Refused::No;
}

bool lastReplaceFoundFileChanged()
{
    return refused == Refused::FileChanged || refused == Refused::FileMayBeChanged;
}

std::string lastReplaceNote()
{
    switch (refused) {
    case Refused::FileOpen:
        return " (" + refusedBy + " has it open)";
    case Refused::FileChanged:
        return " (another program changed it while Seabass waited for it)";
    case Refused::FileMayBeChanged:
        return " (another program had it open and may have changed it)";
    case Refused::NotOurs:
        return " (" + std::string(NotOursReason) + ")";
    case Refused::TempInTheWay:
        return " (" + tempInTheWayReason() + ")";
    case Refused::No:
        break;
    }
    return "";
}

void noteCouldNotLook()
{
    couldNotLook = true;
}

void forgetWhyNotWritten()
{
    refused = Refused::No;
    couldNotLook = false;
    lastWriteFailure = {};
}

bool notWrittenForWantOfALook()
{
    return couldNotLook;
}

std::string whyNotWritten()
{
    if (couldNotLook) {
        return "Seabass could not check it for changes first";
    }
    if (refused == Refused::NotOurs) {
        return NotOursReason;
    }
    if (refused == Refused::TempInTheWay) {
        return tempInTheWayReason();
    }
    if (refused != Refused::No) {
        return refused == Refused::FileOpen           ? refusedBy + " has it open"
               : refused == Refused::FileMayBeChanged ? "another program had it open and may have changed it"
                                                      : "another program changed it while Seabass waited for it";
    }
    return meansNoRoom(lastDurableWriteFailure()) ? "the stick is full" : "it could not be written";
}

std::function<bool(const std::string &path)> &fileIsOpenForTesting()
{
    static std::function<bool(const std::string &)> hook;
    return hook;
}

#if defined(_WIN32)

bool fsyncDirectoryContaining(const std::string &filePath, std::error_code *error)
{
    WorkCounters::instance().noteDirectorySync();
    if (const std::error_code failed = injectedDirectorySyncFailure(filePath)) {
        if (error) {
            *error = failed;
        }
        return false;
    }
    // No direct equivalent needed on Windows: FlushFileBuffers on the
    // file itself already forces the data durable, and MoveFileEx-based
    // renames (what std::filesystem::rename uses here) don't have the
    // same "directory entry update" durability gap POSIX rename does.
    return true;
}

#else

// Standard "durable rename" pattern: fsync-ing the file's own data
// isn't enough by itself -- the directory entry the rename just updated
// also needs to be flushed, or a crash right after a successful rename
// can still lose that update on some filesystems/media.
bool fsyncDirectoryContaining(const std::string &filePath, std::error_code *error)
{
    WorkCounters::instance().noteDirectorySync();
    if (const std::error_code failed = injectedDirectorySyncFailure(filePath)) {
        noteLostFlush(pathFromUtf8(filePath), failed);
        if (error) {
            *error = failed;
        }
        return false;
    }
    fs::path dir = pathFromUtf8(filePath).parent_path();
    if (dir.empty()) {
        dir = ".";
    }
    const int dirFd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (dirFd < 0) {
        const std::error_code failed(errno, std::generic_category());
        noteLostFlush(dir / "entry", failed);
        if (error) {
            *error = failed;
        }
        return false;
    }
    const std::string folder = pathToUtf8(dir);
    int why = 0;
#if defined(__linux__)
    if (isOnFat(dirFd, folder)) {
        WorkCounters::instance().noteFilesystemFlush();
        why = failureOfFlush(::syncfs(dirFd), FolderFlushStep::Filesystem, folder);
        if (why != 0) {
            // The system says a lost write once. It may be one of a writer
            // that flushes its files later and would now hear of none.
            DeferredCloses::instance().flushFailed(folder, std::error_code(why, std::generic_category()));
        }
    }
#endif
    // Also after a failure: what can still be written is. And after a
    // syncfs() that worked, which leaves the device's write cache alone.
    if (const int folderWhy = failureOfFlush(::fsync(dirFd), FolderFlushStep::Folder, folder);
        why == 0 && !meansFoldersAreNotFlushedHere(folderWhy)) {
        why = folderWhy;
    }
    ::close(dirFd);
    if (why != 0) {
        const std::error_code failed(why, std::generic_category());
        noteLostFlush(dir / "entry", failed);
        if (error) {
            *error = failed;
        }
    }
    return why == 0;
}

#endif

bool appendToFileDurably(const std::string &path, const std::string &data)
{
    WorkCounters::instance().noteDurableFileWrite();
    const fs::path file = pathFromUtf8(path);
    const bool existed = fs::exists(longPathSafe(file));
    if (!appendDurably(file, data)) {
        return false;
    }
    if (!existed) {
        // A file this call created is a new directory entry, and that
        // entry needs the same flush a rename does -- otherwise the very
        // first line written to a fresh manifest is the one a pulled
        // stick loses.
        fsyncDirectoryContaining(path);
    }
    noteDurableWriteLanded(path);
    return true;
}

namespace
{

enum class DirectorySync { Now, Later };

bool writeAtomic(const std::string &path, const std::string &data, DirectorySync directorySync, WhenOpen whenOpen,
                 const std::function<MayReplace()> &mayReplace = {})
{
    WorkCounters::instance().noteDurableFileWrite();
    refused = Refused::No;
    couldNotLook = false;
    DurableWriteObserver *const observer = writeObserver;
    const std::string digest = observer ? observer->digest(path, data) : std::string();
    lastWriteFailure = {};
    const fs::path target = pathFromUtf8(path);
    fs::path tempPath = target;
    tempPath += ".tmp-seabass-write";
#if defined(_WIN32)
    const bool closeLaterAllowed = false;
#else
    const bool closeLaterAllowed = mayCloseLater(path, data);
#endif
    if (!tempNameIsFree(tempPath)) {
        return false;
    }
    if (!writeFileDurably(tempPath, data, closeLaterAllowed)) {
        if (refused != Refused::TempInTheWay) {
            std::error_code removeEc;
            fs::remove(longPathSafe(tempPath), removeEc);
        }
        return false;
    }

    std::error_code replaceEc;
    if (!replaceFile(tempPath, target, data.size(), whenOpen, mayReplace, &replaceEc)) {
        // A rename can need a new directory cluster, and meet a full stick.
        noteWriteFailure(replaceEc);
        // What is at the temporary name now is not Seabass's to remove.
        if (refused != Refused::NotOurs) {
            std::error_code ec;
            fs::remove(longPathSafe(tempPath), ec);
        }
        return false;
    }
    if (directorySync == DirectorySync::Now) {
        fsyncDirectoryContaining(path);
    }
    if (isAnalysisFilePath(path) || isExportPdbPath(path) || isEngineDbPath(path)) {
        noteAnalysisFileWritten(path);
    }
    noteDurableWriteLanded(path);
    if (observer) {
        observer->landed(path, digest);
    }
    return true;
}

}  // namespace

bool observingDurableWrites()
{
    return writeObserver != nullptr;
}

void noteMayBeWritten(const std::string &path)
{
    if (writeObserver) {
        writeObserver->mayBeWritten(path);
    }
}

void noteSettledInPlace(const std::string &path, const std::string &whole)
{
    if (writeObserver) {
        writeObserver->settled(path, whole);
    }
}

std::error_code lastDurableWriteFailure() noexcept
{
    return lastWriteFailure;
}

bool meansNoRoom(const std::error_code &error) noexcept
{
    if (error == std::errc::no_space_on_device) {
        return true;
    }
#if defined(_WIN32)
    // Not every standard library maps these system codes to the condition.
    if (error.category() == std::system_category()
        && (error.value() == ERROR_DISK_FULL || error.value() == ERROR_HANDLE_DISK_FULL
            || error.value() == ERROR_DISK_QUOTA_EXCEEDED)) {
        return true;
    }
#endif
#if defined(EDQUOT)
    if (error == std::error_condition(EDQUOT, std::generic_category())) {
        return true;
    }
#endif
    return false;
}

bool writeFileDurablyAtomic(const std::string &path, const std::string &data, WhenOpen whenOpen,
                            const std::function<MayReplace()> &mayReplace)
{
    return writeAtomic(path, data, DirectorySync::Now, whenOpen, mayReplace);
}

bool writeFileDurablyAtomicDirectoryLater(const std::string &path, const std::string &data)
{
    return writeAtomic(path, data, DirectorySync::Later, WhenOpen::Wait);
}

DeferredDurableWrites::DeferredDurableWrites() = default;

DeferredDurableWrites::~DeferredDurableWrites()
{
    discard();
}

bool DeferredDurableWrites::write(const std::string &path, const std::string &data)
{
    refused = Refused::No;
    if (pending(path)) {
        return true;
    }
    const fs::path target = pathFromUtf8(path);
    fs::path tempPath = target;
    tempPath += ".tmp-seabass-write";
#if defined(_WIN32)
    const bool closeLaterAllowed = false;
#else
    const bool closeLaterAllowed = mayCloseLater(path, data);
#endif
    if (!tempNameIsFree(tempPath)) {
        return false;
    }
    // Noted before the write: a temp that fails halfway is still taken away.
    m_entries.push_back({path, pathToUtf8(tempPath), data.size(), writeObserver,
                         writeObserver ? writeObserver->digest(path, data) : std::string()});
    m_lateCloses.add(pathToUtf8(tempPath));
    if (!writeFileDurably(tempPath, data, closeLaterAllowed, /*flush=*/false)) {
        if (refused == Refused::TempInTheWay) {
            // Not Seabass's to take away (keepFirst() would). Nothing was
            // opened, so nothing is being closed either.
            m_entries.pop_back();
            return false;
        }
        keepFirst(m_entries.size() - 1);
        return false;
    }
    return true;
}

bool DeferredDurableWrites::pending(const std::string &path) const
{
    return std::any_of(m_entries.begin(), m_entries.end(), [&](const Entry &e) { return e.path == path; });
}

std::size_t DeferredDurableWrites::size() const
{
    return m_entries.size();
}

void DeferredDurableWrites::keepFirst(std::size_t count)
{
    if (count >= m_entries.size()) {
        return;
    }
    // A descriptor still being closed is no reason to keep the name:
    // POSIX removes a name with the file open.
    for (std::size_t i = count; i < m_entries.size(); ++i) {
        std::error_code ec;
        fs::remove(longPathSafe(pathFromUtf8(m_entries[i].temp)), ec);
    }
    m_entries.resize(count);
}

void DeferredDurableWrites::discard()
{
    keepFirst(0);
}

bool DeferredDurableWrites::commit(std::string &error)
{
    error.clear();
    if (m_entries.empty()) {
        return true;
    }
    const auto failWith = [&](const std::string &path, const std::string &why) {
        error = "could not write " + path + (why.empty() ? std::string() : " (" + why + ")");
        discard();
        return false;
    };
    // Each folder once, in the order first written, by its first file.
    std::vector<std::string> folders;
    std::vector<std::string> firstFiles;
    for (const Entry &e : m_entries) {
        const std::string folder = pathToUtf8(pathFromUtf8(e.path).parent_path());
        if (std::find(folders.begin(), folders.end(), folder) == folders.end()) {
            folders.push_back(folder);
            firstFiles.push_back(e.path);
        }
    }
    // The flush. It waits for every close first (flushFilesystemOfChecked()),
    // and a write the device lost is said here, since none was flushed on
    // its own: Linux keeps an error of writeback for a later syncfs() to
    // say, macOS answers it on the volume's full sync. Each filesystem
    // once: folders on the same device share one flush.
#if !defined(_WIN32)
    std::vector<dev_t> flushedDevices;
#endif
    bool flushedEach = false;
    for (std::size_t f = 0; f < folders.size(); ++f) {
        const std::string &folder = folders[f];
#if !defined(_WIN32)
        struct stat folderStat {};
        const bool knownDevice = ::stat(pathFromUtf8(folder).c_str(), &folderStat) == 0;
        if (knownDevice) {
            if (std::find(flushedDevices.begin(), flushedDevices.end(), folderStat.st_dev) != flushedDevices.end()) {
                continue;
            }
            flushedDevices.push_back(folderStat.st_dev);
        }
#endif
        std::error_code flushError;
        FilesystemFlush flushed = flushFilesystemOfChecked(folder, flushError);
#if defined(__APPLE__)
        // The volume's full sync is the only flush a batch has on macOS, so
        // a test's failing flush stands in for its answer here, as it does
        // in the file flush on Linux and Windows.
        if (flushed == FilesystemFlush::Done) {
            const std::string &firstTemp =
                std::find_if(m_entries.begin(), m_entries.end(), [&](const Entry &e) {
                    return e.path == firstFiles[f];
                })->temp;
            if (failsForTests(pathFromUtf8(firstTemp), DurableStep::Flush)) {
                flushError = std::error_code(errno, std::generic_category());
                flushed = FilesystemFlush::Failed;
                noteDeviceWriteError(pathFromUtf8(firstFiles[f]), flushError);
            }
        }
#endif
        if (flushed == FilesystemFlush::Failed) {
            return failWith(firstFiles[f], flushError ? flushError.message() : std::string());
        }
#if !defined(_WIN32) && !defined(__APPLE__)
        if (flushed == FilesystemFlush::Done) {
            // syncfs() wrote the data out, but on vfat and exFAT it leaves
            // it in the device's write cache: neither filesystem sends a
            // cache flush from syncfs(), only from a file's fsync. One file
            // of this filesystem then, which flushes the cache for all of
            // them; the rest of its data is already written, so this costs
            // one flush, not one per file.
            const std::string &firstTemp =
                std::find_if(m_entries.begin(), m_entries.end(), [&](const Entry &e) {
                    return e.path == firstFiles[f];
                })->temp;
            std::error_code fileError;
            if (!flushWrittenFile(pathFromUtf8(firstTemp), fileError)) {
                return failWith(firstFiles[f], fileError ? fileError.message() : std::string());
            }
        }
#endif
        if (flushed == FilesystemFlush::Unsupported && !flushedEach) {
            // Windows: no flush of a whole volume without elevation. Each
            // file then, as writeFileDurablyAtomic() does.
            flushedEach = true;
            for (const Entry &e : m_entries) {
                std::error_code fileError;
                if (!flushWrittenFile(pathFromUtf8(e.temp), fileError)) {
                    return failWith(e.path, fileError ? fileError.message() : std::string());
                }
            }
        }
    }
    // The data of a file whose close failed is in doubt.
    if (const std::error_code failed = m_lateCloses.failure()) {
        return failWith(m_entries.front().path, failed.message());
    }
    // Every temp is on the device: now the names. A rename that fails
    // leaves the ones before it at their names, whole; the caller's own
    // rollback takes those away, and the rest of the temps go here.
    for (std::size_t i = 0; i < m_entries.size(); ++i) {
        std::error_code ec;
        if (!replaceFile(pathFromUtf8(m_entries[i].temp), pathFromUtf8(m_entries[i].path), m_entries[i].size,
                         WhenOpen::Wait, {}, &ec)) {
            const std::string path = m_entries[i].path;
            const std::string why = ec ? ec.message() : std::string();
            const std::string note = lastReplaceNote();
            const bool open = refused == Refused::FileOpen;
            const bool changed = lastReplaceFoundFileChanged();
            // What is at its temporary name now is not Seabass's to remove.
            const bool notOurs = refused == Refused::NotOurs;
            m_entries.erase(m_entries.begin(), m_entries.begin() + static_cast<std::ptrdiff_t>(i + (notOurs ? 1 : 0)));
            for (const std::string &file : firstFiles) {
                fsyncDirectoryContaining(file);
            }
            (void)failWith(path, why);
            error += note;
            if (open) {
                error += refusedBy == "another program" ? std::string(". Close the program that has it open and save again.")
                                                        : ". Close " + refusedBy + ", then save again.";
            } else if (changed || notOurs) {
                error += ". Open the stick again to see what is on it now.";
            }
            return false;
        }
    }
    // The names are durable only once their folders are: a folder that
    // cannot be flushed fails the batch, and the caller's rollback takes
    // the renamed files away again (every temp is renamed by now).
    for (const std::string &file : firstFiles) {
        std::error_code syncError;
        if (!fsyncDirectoryContaining(file, &syncError)) {
            m_entries.clear();
            error = "could not write " + file + (syncError ? " (" + syncError.message() + ")" : std::string());
            return false;
        }
    }
    for (const Entry &e : m_entries) {
        noteDurableWriteLanded(e.path);
        if (isAnalysisFilePath(e.path) || isExportPdbPath(e.path) || isEngineDbPath(e.path)) {
            noteAnalysisFileWritten(e.path);
        }
        if (e.observer) {
            e.observer->landed(e.path, e.digest);
        }
    }
    m_entries.clear();
    return true;
}

bool fsyncDirectoriesContaining(const std::vector<std::string> &filePaths, std::error_code *error)
{
    bool ok = true;
    std::set<fs::path> done;
    for (const std::string &file : filePaths) {
        if (!done.insert(pathFromUtf8(file).parent_path()).second) {
            continue;
        }
        std::error_code why;
        if (!fsyncDirectoryContaining(file, &why) && std::exchange(ok, false) && error) {
            *error = why;
        }
    }
    return ok;
}

PendingDirectorySync::PendingDirectorySync(std::string filePath)
    : m_filePath(std::move(filePath))
{
}

PendingDirectorySync::~PendingDirectorySync()
{
    if (!m_owed) {
        return;
    }
    // A destructor is noexcept, and this one often runs while an exception
    // unwinds: nothing may escape it. The flush is best effort here, as it
    // is in every durable write (a directory that cannot be opened for
    // fsync is not an error there either).
    try {
        fsyncDirectoryContaining(m_filePath);
    } catch (...) {
    }
}

void PendingDirectorySync::coveredBy(const std::string &laterPath)
{
    if (pathFromUtf8(laterPath).parent_path() == pathFromUtf8(m_filePath).parent_path()) {
        m_owed = false;
    }
}

bool copyFileDurablyAtomic(const std::string &sourcePath, const std::string &targetPath, WhenOpen whenOpen,
                           const std::function<MayReplace()> &mayReplace)
{
    // The size first, and it is the whole guard. `buffer << in.rdbuf()`
    // used to be followed by `if (in.bad())`, which cannot fire:
    // extraction through the streambuf never touches the ifstream's
    // state bits, so a read that stops halfway leaves the stream
    // looking untouched. Measured on both platforms rather than argued:
    //
    //   Linux, libstdc++, a damaged stick   got 131072 of 274432,
    //                                       bad=0 fail=0 eof=0
    //   macOS, libc++, a refused read       got 0,
    //                                       bad=0 fail=0 eof=0
    //
    // Nothing is set anywhere. So this wrote a truncated file durably
    // and atomically over the target and returned true -- against a
    // header that promises the opposite -- and its two callers are the
    // rollback putting a checkpoint back and the commit of a
    // scratch-built catalog onto the stick. A dying stick could have a
    // half-read catalog written over its good one, reported as success.
    //
    // Not badbit, because badbit does not survive the platform (see
    // FileEntrySource::readFailed(), fixed for the same reason): what
    // was read has to equal what the file says it holds.
    refused = Refused::No;
    couldNotLook = false;
    const fs::path source = longPathSafe(pathFromUtf8(sourcePath));
    std::error_code sizeEc;
    const std::uintmax_t declared = fs::file_size(source, sizeEc);
    if (sizeEc) {
        return false;
    }
    std::ifstream in(source, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string bytes = buffer.str();
    // An empty source is indistinguishable from failing at byte 0, which
    // is why the comparison is against the declared size rather than
    // against zero.
    if (bytes.size() != declared) {
        return false;
    }
    return writeAtomic(targetPath, bytes, DirectorySync::Now, whenOpen, mayReplace);
}

#if defined(_WIN32)

void startDeferredCloses() noexcept {}
void drainDeferredCloses() noexcept {}

std::size_t deferredClosesPending()
{
    return 0;
}

// Nothing is closed later on Windows.
struct LateCloses::Told
{
};
LateCloses::LateCloses(const std::string &) {}
LateCloses::~LateCloses() = default;
void LateCloses::add(const std::string &) {}
void LateCloses::wait() const noexcept {}
std::error_code LateCloses::failure(std::string *) const
{
    return {};
}

void setDeferredCloseDelayForTesting(unsigned) {}
void setDeferredCloseFailureForTesting(std::function<int(const std::string &)>) {}
void setDeferredWaitSliceForTesting(unsigned) {}
void setDeferredCloseStallObserverForTesting(std::function<void(const std::string &)>) {}

#else

void closeLater(int fd, const std::string &name, std::string_view firstBytes)
{
    if (mayCloseLater(name, firstBytes)) {
        try {
            DeferredCloses::instance().add(fd, name);
            return;
        } catch (...) {
            // No room for it in the pool (an allocation, a lock): closed
            // here instead, so the descriptor is never lost.
        }
    }
    DeferredCloses::instance().closeNow(fd, name);
}

LateCloses::LateCloses(const std::string &root) : m_told(std::make_unique<Told>())
{
    if (!root.empty()) {
        m_told->root = closeKey(root);
        m_told->folder = m_told->root;
    }
    DeferredCloses::instance().tell(m_told.get());
}

LateCloses::~LateCloses()
{
    DeferredCloses::instance().tellNoMore(m_told.get());
}

void LateCloses::add(const std::string &file)
{
    DeferredCloses::instance().add(*m_told, file);
}

void LateCloses::wait() const noexcept
{
    try {
        DeferredCloses::instance().drain(*m_told);
    } catch (...) {
    }
}

std::error_code LateCloses::failure(std::string *file) const
{
    const auto [error, failed] = DeferredCloses::instance().failureOf(*m_told);
    if (error && file != nullptr) {
        *file = failed;
    }
    return error;
}

void startDeferredCloses() noexcept
{
    try {
        DeferredCloses::instance().start();
    } catch (...) {
        // Started by the first closeLater() instead.
    }
}

void drainDeferredCloses() noexcept
{
    try {
        DeferredCloses::instance().drain();
    } catch (...) {
    }
}

std::size_t deferredClosesPending()
{
    return DeferredCloses::instance().pending();
}

void setDeferredCloseDelayForTesting(unsigned milliseconds)
{
    DeferredCloses::instance().setDelay(milliseconds);
}

void setDeferredCloseFailureForTesting(std::function<int(const std::string &)> failure)
{
    DeferredCloses::instance().setFailure(std::move(failure));
}

void setDeferredWaitSliceForTesting(unsigned milliseconds)
{
    DeferredCloses::instance().setSlice(milliseconds);
}

void setDeferredCloseStallObserverForTesting(std::function<void(const std::string &)> observer)
{
    DeferredCloses::instance().setObserver(std::move(observer));
}

#endif

bool flushFilesystemOf(const std::string &path)
{
    std::error_code error;
    return flushFilesystemOfChecked(path, error) == FilesystemFlush::Done;
}

namespace
{
FilesystemFlushForTests &filesystemFlushForTests()
{
    static FilesystemFlushForTests flush;
    return flush;
}
}  // namespace

void setFilesystemFlushForTests(FilesystemFlushForTests flush)
{
    filesystemFlushForTests() = std::move(flush);
}

void setDurableStepFailureForTests(DurableStepFailureForTests failure)
{
    durableStepFailureForTests() = std::move(failure);
}

void setFileFlushObserverForTests(FileFlushObserverForTests observer)
{
    fileFlushObserverForTests() = std::move(observer);
}

namespace
{
FilesystemFlush flushNow(const std::string &path, std::error_code &error)
{
    WorkCounters::instance().noteFilesystemFlush();
    if (const FilesystemFlushForTests &standIn = filesystemFlushForTests(); standIn) {
        return standIn(path, error);
    }
#if defined(_WIN32)
    (void)path;
    return FilesystemFlush::Unsupported;
#elif defined(__APPLE__)
    // Answers the error number itself, not -1 with errno; errno covers an
    // older system that does it the other way.
    const int answer = ::sync_volume_np(path.c_str(), SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT);
    if (answer == 0) {
        return FilesystemFlush::Done;
    }
    error = std::error_code(answer > 0 ? answer : errno, std::generic_category());
    return FilesystemFlush::Failed;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error = std::error_code(errno, std::generic_category());
        return FilesystemFlush::Failed;
    }
    if (::syncfs(fd) != 0) {
        error = std::error_code(errno, std::generic_category());
        ::close(fd);
        return FilesystemFlush::Failed;
    }
    ::close(fd);
    return FilesystemFlush::Done;
#endif
}
}  // namespace

FilesystemFlush flushFilesystemOfChecked(const std::string &path, std::error_code &error, const LateCloses *closes)
{
    error.clear();
    // The closes first: on a FAT stick a close still writes the file's
    // directory entry, and this is the flush that is meant to leave
    // nothing behind.
    if (closes == nullptr) {
        drainDeferredCloses();
    } else {
        closes->wait();
    }
    const FilesystemFlush flushed = flushNow(path, error);
    if (flushed == FilesystemFlush::Failed) {
        noteLostFlush(pathFromUtf8(path) / "entry", error);
    }
#if defined(__linux__)
    // The system says a lost write once, and this flush may have heard one
    // of another writer's.
    if (flushed == FilesystemFlush::Failed && (error == std::errc::io_error || meansNoRoom(error))) {
        DeferredCloses::instance().flushFailed(path, error, closes != nullptr ? closes->m_told.get() : nullptr);
    }
#endif
    if (closes == nullptr || flushed == FilesystemFlush::Failed) {
        return flushed;
    }
    // Asked after the flush, which still puts the other files out.
    error = closes->failure();
    return error ? FilesystemFlush::Failed : flushed;
}

bool flushWrittenFiles(const std::string &root, const std::vector<std::string> &files, std::string &error,
                       const LateCloses *closes)
{
    error.clear();
    // The files by filesystem: the root's first, then any other a folder
    // under it is the mount point of. One group on Windows, which has no
    // filesystem to flush as a whole and flushes the files one by one.
    struct Group
    {
        std::string folder;
        std::vector<std::string> files;
#if !defined(_WIN32)
        dev_t device = 0;
#endif
    };
    std::vector<Group> groups;
    const auto groupOf = [&groups](const std::string &folder) -> Group * {
#if defined(_WIN32)
        if (groups.empty()) {
            groups.push_back(Group{folder, {}});
        }
        return &groups.front();
#else
        struct stat st {};
        if (::stat(pathFromUtf8(folder).c_str(), &st) != 0) {
            return nullptr;
        }
        for (Group &group : groups) {
            if (group.device == st.st_dev) {
                return &group;
            }
        }
        groups.push_back(Group{folder, {}, st.st_dev});
        return &groups.back();
#endif
    };
    if (groupOf(root) == nullptr) {
        error = "could not flush " + root + ": " + std::error_code(errno, std::generic_category()).message();
        return false;
    }
    std::string lastFolder;
    Group *lastGroup = nullptr;
    for (const std::string &file : files) {
        // Files come folder by folder: one stat per folder, not per file.
        const std::string folder = pathToUtf8(pathFromUtf8(file).parent_path());
        if (lastGroup == nullptr || folder != lastFolder) {
            lastGroup = groupOf(folder);
            lastFolder = folder;
        }
        if (lastGroup == nullptr) {
            error = "could not flush " + file + ": " + std::error_code(errno, std::generic_category()).message();
            return false;
        }
        lastGroup->files.push_back(file);
    }
    for (const Group &group : groups) {
        std::error_code flushError;
        const FilesystemFlush flushed = flushFilesystemOfChecked(group.folder, flushError, closes);
        if (flushed == FilesystemFlush::Failed) {
            noteDeviceWriteError(pathFromUtf8(group.folder) / "entry", flushError);
            error = "could not flush " + group.folder + ": " + flushError.message();
            return false;
        }
        if (flushed == FilesystemFlush::Unsupported) {
            for (const std::string &file : group.files) {
                std::error_code fileError;
                if (!flushWrittenFile(pathFromUtf8(file), fileError)) {
                    error = "could not flush " + file + ": " + fileError.message();
                    return false;
                }
            }
            continue;
        }
#if !defined(_WIN32) && !defined(__APPLE__)
        // syncfs() wrote it all out; one fsync then for the device's write
        // cache, which vfat and exFAT flush only from a file's fsync.
        if (!group.files.empty()) {
            std::error_code fileError;
            if (!flushWrittenFile(pathFromUtf8(group.files.back()), fileError)) {
                error = "could not flush " + group.files.back() + ": " + fileError.message();
                return false;
            }
        } else {
            std::error_code folderError;
            if (!fsyncDirectoryContaining(pathToUtf8(pathFromUtf8(group.folder) / "x"), &folderError)) {
                error = "could not flush " + group.folder + ": " + folderError.message();
                return false;
            }
        }
#endif
    }
    return true;
}

namespace
{

// The analysis file writes noted and not yet taken by every reader:
// `paths` are the writes after the first `base`, in order. `readers`
// holds each reader alive and the serial it has taken up to.
struct AnalysisFileWrites
{
    std::mutex lock;
    std::deque<std::string> paths;
    std::uint64_t base = 0;
    std::atomic<std::uint64_t> serial{0};
    std::map<const AnalysisFileWriteReader *, std::uint64_t> readers;

    // Lets go of the paths every reader alive has taken. Caller holds
    // `lock`.
    void trim()
    {
        if (readers.empty()) {
            return;
        }
        std::uint64_t oldest = serial.load();
        for (const auto &[reader, seen] : readers) {
            oldest = std::min(oldest, seen);
        }
        if (oldest > base) {
            paths.erase(paths.begin(), paths.begin() + static_cast<std::ptrdiff_t>(oldest - base));
            base = oldest;
        }
    }
};

AnalysisFileWrites &analysisFileWrites()
{
    static AnalysisFileWrites writes;
    return writes;
}

}  // namespace

bool isAnalysisFilePath(const std::string &path)
{
    if (path.size() < 4) {
        return false;
    }
    std::string extension = path.substr(path.size() - 4);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return extension == ".DAT" || extension == ".EXT" || extension == ".2EX";
}

bool isExportPdbPath(const std::string &path)
{
    constexpr std::string_view name = "export.pdb";
    if (path.size() < name.size()) {
        return false;
    }
    const std::size_t at = path.size() - name.size();
    if (at > 0 && path[at - 1] != '/' && path[at - 1] != '\\') {
        return false;
    }
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(path[at + i])) != name[i]) {
            return false;
        }
    }
    return true;
}

bool isEngineDbPath(const std::string &path)
{
    constexpr std::string_view name = "database2/m.db";
    if (path.size() < name.size()) {
        return false;
    }
    const std::size_t at = path.size() - name.size();
    if (at > 0 && path[at - 1] != '/' && path[at - 1] != '\\') {
        return false;
    }
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(path[at + i])));
        if (c != name[i] && !(name[i] == '/' && c == '\\')) {
            return false;
        }
    }
    return true;
}

void noteAnalysisFileWritten(const std::string &path)
{
    AnalysisFileWrites &writes = analysisFileWrites();
    const std::lock_guard<std::mutex> guard(writes.lock);
    writes.paths.push_back(path);
    if (writes.paths.size() > AnalysisFileWritesHeld) {
        writes.base += writes.paths.size();
        writes.paths.clear();
    }
    writes.serial.store(writes.base + writes.paths.size());
}

std::uint64_t analysisFileWriteSerial()
{
    return analysisFileWrites().serial.load();
}

std::size_t analysisFileWritesHeldNow()
{
    AnalysisFileWrites &writes = analysisFileWrites();
    const std::lock_guard<std::mutex> guard(writes.lock);
    return writes.paths.size();
}

AnalysisFileWriteReader::AnalysisFileWriteReader()
{
    AnalysisFileWrites &writes = analysisFileWrites();
    const std::lock_guard<std::mutex> guard(writes.lock);
    writes.readers[this] = 0;
}

AnalysisFileWriteReader::~AnalysisFileWriteReader()
{
    AnalysisFileWrites &writes = analysisFileWrites();
    const std::lock_guard<std::mutex> guard(writes.lock);
    writes.readers.erase(this);
    writes.trim();
}

bool AnalysisFileWriteReader::behind() const
{
    return analysisFileWrites().serial.load() != m_seen;
}

AnalysisFileWriteReader::Writes AnalysisFileWriteReader::take()
{
    AnalysisFileWrites &writes = analysisFileWrites();
    const std::lock_guard<std::mutex> guard(writes.lock);
    Writes taken;
    const std::uint64_t now = writes.serial.load();
    if (m_seen < writes.base) {
        taken.everything = true;
    } else {
        taken.paths.assign(writes.paths.begin() + static_cast<std::ptrdiff_t>(m_seen - writes.base), writes.paths.end());
    }
    m_seen = now;
    writes.readers[this] = now;
    writes.trim();
    return taken;
}

}  // namespace seabass::infrastructure
