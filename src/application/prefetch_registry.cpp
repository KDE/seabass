// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/prefetch_registry.hpp"

#include <algorithm>
#include <optional>
#include <utility>

#include "application/path_key.hpp"

namespace seabass::application
{

namespace
{

// Either is on the other: a stick root and a catalog path on it, or a
// mount point and a task's stick root, whichever way round they come.
bool sameStick(const std::string &a, const std::string &b)
{
    return pathIsAtOrUnder(a, b) || pathIsAtOrUnder(b, a);
}

// Not std::thread::id, which a later thread may get again.
std::uint64_t thisThread()
{
    static std::atomic<std::uint64_t> last{0};
    thread_local const std::uint64_t id = ++last;
    return id;
}

// One and the same place, however spelled: a stick that appears at a
// task's stick root, not in a folder on it.
bool samePlace(const std::string &a, const std::string &b)
{
    return pathIsAtOrUnder(a, b) && pathIsAtOrUnder(b, a);
}

}  // namespace

#if defined(_WIN32)
std::atomic<bool> PrefetchRegistry::s_readsHoldUpWrites{true};
#else
std::atomic<bool> PrefetchRegistry::s_readsHoldUpWrites{false};
#endif

namespace
{
thread_local const ReadingFor *readingFor = nullptr;
}

ReadingFor::ReadingFor(CancellationToken cancel, std::string what)
    : m_cancel(std::move(cancel)), m_what(std::move(what)), m_outer(std::exchange(readingFor, this))
{
}

ReadingFor::~ReadingFor()
{
    readingFor = m_outer;
}

const ReadingFor *ReadingFor::current()
{
    return readingFor;
}

PrefetchRegistry &PrefetchRegistry::instance()
{
    // Never destroyed: a read let go at the end of the process may still
    // release its ticket after every static is gone.
    static PrefetchRegistry *registry = new PrefetchRegistry();
    return *registry;
}

PrefetchRegistry::Ticket &PrefetchRegistry::Ticket::operator=(Ticket &&other) noexcept
{
    if (this != &other) {
        release();
        m_registry = std::exchange(other.m_registry, nullptr);
        m_id = std::exchange(other.m_id, 0);
    }
    return *this;
}

void PrefetchRegistry::Ticket::release()
{
    if (PrefetchRegistry *registry = std::exchange(m_registry, nullptr)) {
        registry->releaseTicket(m_id);
    }
}

void PrefetchRegistry::Ticket::workingHere()
{
    if (m_registry != nullptr) {
        std::lock_guard<std::mutex> lock(m_registry->m_mutex);
        if (const auto it = m_registry->m_live.find(m_id); it != m_registry->m_live.end()) {
            it->second.thread = thisThread();
        }
    }
}

PrefetchRegistry::WriteScope &PrefetchRegistry::WriteScope::operator=(WriteScope &&other) noexcept
{
    if (this != &other) {
        leave();
        m_registry = std::exchange(other.m_registry, nullptr);
        m_id = std::exchange(other.m_id, 0);
        m_entered = other.m_entered;
        m_cameBack = other.m_cameBack;
    }
    return *this;
}

bool PrefetchRegistry::WriteScope::interrupted() const
{
    if (m_registry == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_registry->m_mutex);
    return m_registry->m_quitting || m_registry->m_writers.at(m_id).lost;
}

bool PrefetchRegistry::WriteScope::stickWent() const
{
    if (m_registry == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_registry->m_mutex);
    return m_registry->m_writers.at(m_id).went;
}

void PrefetchRegistry::WriteScope::leave()
{
    if (PrefetchRegistry *registry = std::exchange(m_registry, nullptr)) {
        registry->leaveWrite(m_id);
    }
}

bool PrefetchRegistry::writerOnLocked(const std::string &path) const
{
    return std::any_of(m_writers.begin(), m_writers.end(),
                       [&](const auto &writer) { return sameStick(path, writer.second.root); });
}

bool PrefetchRegistry::countsFor(const Live &live, const Writer &writer)
{
    return live.thread != writer.thread && sameStick(live.path, writer.root);
}

const PrefetchRegistry::Live *PrefetchRegistry::inTheWayLocked(const Writer &writer) const
{
    const auto it = std::find_if(m_live.begin(), m_live.end(),
                                 [&](const auto &live) { return countsFor(live.second, writer); });
    return it == m_live.end() ? nullptr : &it->second;
}

void PrefetchRegistry::oweLocked(const std::string &path, const void *owner, const std::string &key,
                                 const std::function<void()> &rerun, bool parked)
{
    if (!rerun || owner == nullptr) {
        return;
    }
    std::vector<Owed> &into = parked ? m_parked : m_owed;
    const auto same = [&](const Owed &owed) { return owed.owner == owner && owed.key == key; };
    if (const auto it = std::find_if(into.begin(), into.end(), same); it != into.end()) {
        // Once, with the newest way to start it.
        it->rerun = rerun;
        it->path = path;
        return;
    }
    into.push_back(Owed{path, owner, key, rerun});
}

PrefetchRegistry::Ticket PrefetchRegistry::begin(const std::string &path, CancellationToken cancel, const void *owner,
                                                 std::string key, std::function<void()> rerun)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_quitting) {
        return {};
    }
    if (writerOnLocked(path)) {
        oweLocked(path, owner, key, rerun, false);
        return {};
    }
    const std::uint64_t id = m_nextId++;
    m_live.emplace(id, Live{path, std::move(cancel), owner, std::move(key), std::move(rerun), 0, {}});
    ++m_admitted;
    return Ticket(this, id);
}

PrefetchRegistry::Ticket PrefetchRegistry::beginRead(const std::string &path, CancellationToken stop,
                                                     const CancellationToken &cancel, bool mayWait)
{
    if (!readsHoldUpWrites() || !mayWait) {
        return {};
    }
    const std::uint64_t me = thisThread();
    const ReadingFor *page = ReadingFor::current();
    std::unique_lock<std::mutex> lock(m_mutex);
    if (std::any_of(m_writers.begin(), m_writers.end(), [&](const auto &writer) { return writer.second.thread == me; })) {
        return {};
    }
    const bool holding =
        std::any_of(m_live.begin(), m_live.end(), [&](const auto &live) { return live.second.thread == me; });
    if (!holding && writerOnLocked(path)) {
        const CancellationToken either = page != nullptr ? CancellationToken::either(cancel, page->cancel()) : cancel;
        const auto writing = [&] {
            return std::any_of(m_writers.begin(), m_writers.end(), [&](const auto &entry) {
                const Writer &writer = entry.second;
                return sameStick(path, writer.root) && !writer.gone && !writer.closed && !writer.notIt
                       && !writer.elsewhere;
            });
        };
        // Its hook takes m_mutex, and may run on this very thread's behalf.
        lock.unlock();
        const CancellationToken::Subscription woken = either.onCancel([this] { wakeWriters(); });
        lock.lock();
        m_released.wait(lock, [&] { return m_quitting || either.cancelled() || !writing(); });
        if (writing()) {
            throw OperationCancelled();
        }
        if (writerOnLocked(path)) {
            // Its stick went, and may be back: a pass given no ticket
            // would read on without being held up by the save that is
            // waiting for the stick, so it ends instead (#271).
            throw OperationCancelled();
        }
    }
    const std::uint64_t id = m_nextId++;
    m_live.emplace(id, Live{path, std::move(stop), nullptr, {}, {}, me, page != nullptr ? page->what() : std::string()});
    return Ticket(this, id);
}

bool PrefetchRegistry::pauseWhileWritten(const std::string &path, std::chrono::milliseconds pause)
{
    const ReadingFor *page = ReadingFor::current();
    if (page == nullptr) {
        return false;
    }
    const std::uint64_t me = thisThread();
    const CancellationToken cancel = page->cancel();
    bool lost = false;
    const auto written = [&] {
        bool any = false;
        for (const auto &[id, writer] : m_writers) {
            if (writer.thread == me) {
                return false;  // what its own task reads
            }
            if (writer.writes && sameStick(path, writer.root)) {
                any = true;
                lost = lost || writer.lost;
            }
        }
        return any;
    };
    // Its hook takes m_mutex.
    const CancellationToken::Subscription woken = cancel.onCancel([this] { wakeWriters(); });
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!written()) {
        return false;
    }
    m_released.wait_for(lock, pause, [&] { return !written() || lost || m_quitting || cancel.cancelled(); });
    if (lost || m_quitting || cancel.cancelled()) {
        throw OperationCancelled();
    }
    return true;
}

void PrefetchRegistry::releaseTicket(std::uint64_t id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Gone already when its stick was: then this changes nothing.
        m_live.erase(id);
    }
    m_released.notify_all();
}

void PrefetchRegistry::forgetOwner(const void *owner)
{
    std::lock_guard<std::mutex> running(m_runMutex);
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto mine = [owner](const Owed &owed) { return owed.owner == owner; };
    std::erase_if(m_owed, mine);
    std::erase_if(m_parked, mine);
    for (auto &[id, live] : m_live) {
        if (live.owner == owner) {
            // Still running, and still waited for; only never run again.
            live.owner = nullptr;
            live.rerun = nullptr;
        }
    }
}

void PrefetchRegistry::watchWrites(const void *owner, const std::string &path, std::function<void()> onWrite)
{
    std::lock_guard<std::mutex> watching(m_watchMutex);
    m_watches.insert_or_assign(owner, Watch{path, std::move(onWrite)});
}

void PrefetchRegistry::forgetWriteWatch(const void *owner)
{
    std::lock_guard<std::mutex> watching(m_watchMutex);
    m_watches.erase(owner);
}

bool PrefetchRegistry::writing(const std::string &path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return writerOnLocked(path);
}

PrefetchRegistry::WriteScope PrefetchRegistry::beginWrite(const std::string &stickRoot, const WaitOptions &options)
{
    // The task's own token wakes it: no caller has to remember to.
    const CancellationToken::Subscription woken = options.cancel.onCancel([this] { wakeWriters(); });
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_quitting) {
        return WriteScope(nullptr, 0, Entered::Quitting, false);
    }
    const std::uint64_t id = m_nextId++;
    Writer entry;
    entry.root = stickRoot;
    entry.identity = options.stickIdentity;
    entry.serial = options.stickSerial;
    entry.thread = thisThread();
    m_writers.emplace(id, std::move(entry));
    // Every read on the stick is told to stop, a prefetch owed a rerun. Told
    // outside the lock: a token's hooks may take it.
    std::vector<CancellationToken> stop;
    for (auto &[ticket, live] : m_live) {
        if (countsFor(live, m_writers.at(id))) {
            stop.push_back(live.cancel);
            oweLocked(live.path, live.owner, live.key, live.rerun, false);
        }
    }
    lock.unlock();
    {
        std::lock_guard<std::mutex> watching(m_watchMutex);
        for (const auto &[owner, watch] : m_watches) {
            if (sameStick(watch.path, stickRoot)) {
                watch.onWrite();
            }
        }
    }
    for (CancellationToken &token : stop) {
        token.cancel();
    }
    lock.lock();
    // Each wake is one of: a ticket let go, the task cancelled, the stick
    // went or came back, the process ending. Nothing here waits on time
    // except the one moment after which the task says it is waiting.
    const auto deadline = std::chrono::steady_clock::now() + options.waitingShownAfter;
    std::optional<std::string> shownWaitingFor;
    bool sawGone = false;
    bool filesFree = !options.heldFile;
    std::string lastHeld;
    std::string shownHeld;
    const auto call = [&](const std::function<void()> &callback) {
        if (callback) {
            lock.unlock();
            callback();
            lock.lock();
        }
    };
    for (;;) {
        const Writer &writer = m_writers.at(id);
        if (m_quitting) {
            return WriteScope(this, id, Entered::Quitting, false);
        }
        if (options.cancel.cancelled()) {
            return WriteScope(this, id, Entered::Cancelled, false);
        }
        if (writer.closed) {
            return WriteScope(this, id, Entered::LibraryClosed, false);
        }
        if (writer.elsewhere) {
            return WriteScope(this, id, Entered::StickElsewhere, false);
        }
        if (writer.notIt) {
            return WriteScope(this, id, Entered::StickGone, false);
        }
        if (writer.gone != sawGone) {
            sawGone = writer.gone;
            filesFree = !options.heldFile;  // asked again on the stick that comes back
            lastHeld.clear();
            if (!std::exchange(shownHeld, {}).empty() && options.onFileHeld) {
                call([&] { options.onFileHeld({}); });
            }
            call(sawGone ? options.onStickGone : options.onStickBack);
            continue;
        }
        const Live *inTheWay = inTheWayLocked(writer);
        if (!writer.gone && inTheWay == nullptr && !filesFree) {
            lock.unlock();
            const std::string held = options.heldFile();
            // Said from the second time on: a virus scanner is gone by then.
            if (held != shownHeld && (held.empty() || held == lastHeld)) {
                shownHeld = held;
                if (options.onFileHeld) {
                    options.onFileHeld(held);
                }
            }
            lastHeld = held;
            lock.lock();
            filesFree = held.empty();
            if (!filesFree) {
                m_released.wait_for(lock, std::chrono::milliseconds(500), [&] {
                    const Writer &now = m_writers.at(id);
                    return m_quitting || options.cancel.cancelled() || now.gone || now.notIt || now.elsewhere || now.closed;
                });
            }
            continue;  // anything may have happened meanwhile
        }
        if (!writer.gone && inTheWay == nullptr) {
            // Under the lock, before the task goes on: anyone asking the
            // task whether it still waits sees the answer flip with it.
            m_writers.at(id).lost = false;
            m_writers.at(id).went = false;
            m_writers.at(id).writes = true;
            if (options.onClear) {
                options.onClear();
            }
            return WriteScope(this, id, Entered::Clear, writer.cameBack);
        }
        const auto changed = [&] {
            const Writer &now = m_writers.at(id);
            const Live *still = inTheWayLocked(now);
            return m_quitting || options.cancel.cancelled() || now.notIt || now.elsewhere || now.closed
                   || now.gone != sawGone
                   || (!now.gone && (still == nullptr || (shownWaitingFor && still->what != *shownWaitingFor)));
        };
        const auto say = [&](const std::string what) {
            shownWaitingFor = what;
            if (options.onWaiting) {
                call([&] { options.onWaiting(what); });
            }
        };
        if (!writer.gone && shownWaitingFor && inTheWay->what != *shownWaitingFor) {
            say(inTheWay->what);
        } else if (!shownWaitingFor && !writer.gone) {
            if (!m_released.wait_until(lock, deadline, changed)) {
                const Live *still = inTheWayLocked(m_writers.at(id));
                say(still != nullptr ? still->what : std::string());
            }
        } else {
            m_released.wait(lock, changed);
        }
    }
}

PrefetchRegistry::WriteScope PrefetchRegistry::beginWrite(const std::string &stickRoot)
{
    return beginWrite(stickRoot, WaitOptions());
}

void PrefetchRegistry::leaveWrite(std::uint64_t id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_writers.erase(id);
    }
    m_released.notify_all();  // the reads that wait for it
    // What is owed on a stick no other task is writing starts again.
    runOwed([this](const Owed &owed) { return !writerOnLocked(owed.path); });
}

void PrefetchRegistry::runOwed(const std::function<bool(const Owed &)> &take)
{
    std::lock_guard<std::mutex> running(m_runMutex);
    std::vector<Owed> due;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_quitting) {
            return;
        }
        for (auto it = m_owed.begin(); it != m_owed.end();) {
            if (take(*it)) {
                due.push_back(std::move(*it));
                it = m_owed.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const Owed &owed : due) {
        try {
            owed.rerun();
        } catch (...) {
            // A rerun that cannot start is a prefetch that does not run:
            // whoever needs the data reads it in the foreground.
        }
    }
}

void PrefetchRegistry::wakeWriters()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
    }
    m_released.notify_all();
}

std::vector<CancellationToken> PrefetchRegistry::goneLocked(const std::string &mountPoint, bool dropOwed)
{
    std::vector<CancellationToken> stop;
    for (auto it = m_live.begin(); it != m_live.end();) {
        if (sameStick(it->second.path, mountPoint)) {
            stop.push_back(it->second.cancel);
            if (!dropOwed) {
                oweLocked(it->second.path, it->second.owner, it->second.key, it->second.rerun, true);
            }
            it = m_live.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_owed.begin(); it != m_owed.end();) {
        if (sameStick(it->path, mountPoint)) {
            if (!dropOwed) {
                oweLocked(it->path, it->owner, it->key, it->rerun, true);
            }
            it = m_owed.erase(it);
        } else {
            ++it;
        }
    }
    if (dropOwed) {
        std::erase_if(m_parked, [&](const Owed &owed) { return sameStick(owed.path, mountPoint); });
    }
    return stop;
}

void PrefetchRegistry::stickGone(const std::string &mountPoint)
{
    if (mountPoint.empty()) {
        return;
    }
    std::vector<CancellationToken> stop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &[id, writer] : m_writers) {
            // The writer's stick is at or under the place that went: a
            // folder library inside the stick it writes is not its stick.
            if (pathIsAtOrUnder(writer.root, mountPoint)) {
                writer.gone = true;
                writer.lost = true;
                writer.went = true;
            }
        }
        stop = goneLocked(mountPoint, false);
    }
    for (CancellationToken &token : stop) {
        token.cancel();
    }
    m_released.notify_all();
}

void PrefetchRegistry::libraryClosed(const std::string &mountPoint)
{
    if (mountPoint.empty()) {
        return;
    }
    std::vector<CancellationToken> stop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &[id, writer] : m_writers) {
            // The writer's stick is at or under the place that went: a
            // folder library inside the stick it writes is not its stick.
            if (pathIsAtOrUnder(writer.root, mountPoint)) {
                writer.closed = true;
                writer.lost = true;
            }
        }
        stop = goneLocked(mountPoint, true);
    }
    for (CancellationToken &token : stop) {
        token.cancel();
    }
    m_released.notify_all();
}

void PrefetchRegistry::stickBack(const std::string &mountPoint, const std::string &strongId, bool returning,
                                 const std::string &serial)
{
    if (mountPoint.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto &[id, writer] : m_writers) {
            const bool copy = !writer.serial.empty() && !serial.empty() && writer.serial != serial;
            const bool itsOwn = !writer.identity.empty() && writer.identity == strongId && !copy;
            if (samePlace(writer.root, mountPoint)) {
                // Its place: its own stick back, or another one there now,
                // whether the task saw its own go or not.
                if (itsOwn && writer.gone) {
                    writer.gone = false;
                    writer.cameBack = true;
                } else if (!itsOwn) {
                    writer.notIt = true;
                    writer.lost = true;
                    // Only where both are known: one nobody can tell apart
                    // may be its own, seen again.
                    writer.went = writer.went || (!writer.identity.empty() && !strongId.empty());
                }
            } else if (itsOwn && writer.gone) {
                writer.elsewhere = true;
            }
        }
        for (auto it = m_parked.begin(); it != m_parked.end();) {
            if (sameStick(it->path, mountPoint)) {
                if (returning) {
                    oweLocked(it->path, it->owner, it->key, it->rerun, false);
                }
                it = m_parked.erase(it);
            } else {
                ++it;
            }
        }
    }
    m_released.notify_all();
    runOwed([this](const Owed &owed) { return !writerOnLocked(owed.path); });
}

void PrefetchRegistry::beginShutdown()
{
    std::vector<CancellationToken> stop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_quitting = true;
        for (auto &[id, live] : m_live) {
            stop.push_back(live.cancel);
        }
        m_owed.clear();
        m_parked.clear();
    }
    for (CancellationToken &token : stop) {
        token.cancel();
    }
    m_released.notify_all();
}

int PrefetchRegistry::liveTicketsForTesting()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<int>(m_live.size());
}

int PrefetchRegistry::owedForTesting()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<int>(m_owed.size() + m_parked.size());
}

std::uint64_t PrefetchRegistry::admittedForTesting()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_admitted;
}

void PrefetchRegistry::resetForTesting()
{
    std::lock_guard<std::mutex> running(m_runMutex);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_live.clear();
    m_writers.clear();
    m_owed.clear();
    m_parked.clear();
    m_quitting = false;
}

}  // namespace seabass::application
