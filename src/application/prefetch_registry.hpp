// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"

namespace seabass::application
{

// What the current thread reads for, while this lives: the token of the
// page that asked, and its name as a save that waits for it says it.
class ReadingFor
{
public:
    ReadingFor(CancellationToken cancel, std::string what);
    ~ReadingFor();
    ReadingFor(const ReadingFor &) = delete;
    ReadingFor &operator=(const ReadingFor &) = delete;

    static const ReadingFor *current();
    const CancellationToken &cancel() const { return m_cancel; }
    const std::string &what() const { return m_what; }

private:
    CancellationToken m_cancel;
    std::string m_what;
    const ReadingFor *m_outer;
};

// Background prefetches give way to the tasks that write a library (#229).
//
// A prefetch is a read Seabass starts on its own to warm a cache or count
// something (the catalog cache's prefetch, the kept analysis counts after
// a save), never one the user asked for. Each holds a Ticket for as long
// as it may have a file of the stick open. A task that is about to replace
// or rewrite the library's files (a save, an undo, a restore) enters a
// WriteScope first: every prefetch on that stick is cancelled, the task
// goes on once the last of them has let go of its files, and no prefetch
// starts on the stick until the task is over. The ones it stopped or kept
// from starting are run again when it is (their `rerun`).
//
// Why: Windows refuses to replace a file another handle has open, and a
// prefetch reading m.db in place made Undo Last Save fail right after a
// save. Linux and macOS allow the replace, so the rule is kept everywhere:
// nothing is replaced while a prefetch has it open.
//
// Reads the user asked for give way too, where an open file cannot be
// replaced (#271, readsHoldUpWrites()): see beginRead().
// The stick write lock is not involved: no ticket ever waits for it, and
// the registry's own mutex is never held while anybody reads or waits for
// I/O, so a read stuck on a pulled stick blocks nothing but the task that
// waits for it, and that one ends as soon as the stick is reported gone,
// the user cancels it, or the process quits.
class PrefetchRegistry
{
public:
    static PrefetchRegistry &instance();

    PrefetchRegistry() = default;
    PrefetchRegistry(const PrefetchRegistry &) = delete;
    PrefetchRegistry &operator=(const PrefetchRegistry &) = delete;

    // A prefetch's hold on its stick. Move only; let go on destruction.
    class Ticket
    {
    public:
        Ticket() = default;
        Ticket(Ticket &&other) noexcept { *this = std::move(other); }
        Ticket &operator=(Ticket &&other) noexcept;
        ~Ticket() { release(); }
        Ticket(const Ticket &) = delete;
        Ticket &operator=(const Ticket &) = delete;

        // False when a task was writing the stick: the prefetch must not
        // start; it is run again (its rerun) once the task is over.
        bool admitted() const { return m_registry != nullptr; }
        // The prefetch has closed every file it opened.
        void release();
        // Called on the thread that does the prefetch's reading: what it
        // reads is this ticket's, and waits for nobody.
        void workingHere();

    private:
        friend class PrefetchRegistry;
        Ticket(PrefetchRegistry *registry, std::uint64_t id) : m_registry(registry), m_id(id) {}
        PrefetchRegistry *m_registry = nullptr;
        std::uint64_t m_id = 0;
    };

    // A prefetch on `path` (a catalog path, or anything else on the stick)
    // asks to start. `cancel` is the token its reads check: cancelled when
    // a task starts writing the stick. `owner` and `key` name it, so a
    // prefetch stopped twice is run again once; `rerun` starts it again.
    // A rerun is called on the thread a task ends on, and never after
    // forgetOwner(owner) has returned: an owner bound to a thread posts
    // itself there.
    Ticket begin(const std::string &path, CancellationToken cancel, const void *owner, std::string key,
                 std::function<void()> rerun);

    // Whether a task waits for the reads the user asked for, and they for
    // it. On Windows only: elsewhere an open file can be replaced, and a
    // save has no reason to wait for a long check. Tests turn it on.
    static bool readsHoldUpWrites() { return s_readsHoldUpWrites.load(); }
    static void setReadsHoldUpWritesForTesting(bool on) { s_readsHoldUpWrites.store(on); }

    // A read of a file on the stick that the user asked for, held for as
    // long as the file is open. Waits while a task writes the stick; ended
    // by `cancel`, the page's own token (ReadingFor) or the end of the
    // process, with OperationCancelled. `stop` is set when a task starts
    // to wait for this read: for one that can start again by itself.
    //
    // Nobody waits here while holding anything, so no two can wait for each
    // other: a thread that holds a read (or works for a ticket) already
    // gets the next one at once, and the reads of the task that writes are
    // neither counted nor held up. When the writer's stick went, the read
    // ends with OperationCancelled too: it would read on without a ticket.
    // `mayWait` false, for the GUI thread: not counted, never held up.
    Ticket beginRead(const std::string &path, CancellationToken stop, const CancellationToken &cancel, bool mayWait);

    // For a page's read (ReadingFor) that found its database changing: true
    // when a task of another thread is past its wait and writes that stick,
    // so that trying again helps, after up to `pause` or until that task is
    // over. False at once otherwise, and for a read no page can cancel.
    // Throws OperationCancelled when the page's token is set, the stick
    // goes, or the process ends. It only ever waits out `pause`, never for
    // the task to end: a task that waits for this read finds its database
    // still, and the read's next try succeeds.
    bool pauseWhileWritten(const std::string &path, std::chrono::milliseconds pause);

    // An owner that goes away: none of its reruns is called after this
    // returns (it waits for one being called right now).
    void forgetOwner(const void *owner);

    enum class Entered {
        Clear,      // no prefetch holds the stick: write
        Cancelled,  // the task's own token was set while it waited
        StickGone,      // the stick went while it waited, and what came back is not it
        StickElsewhere, // the stick went, and came back at another place
        LibraryClosed,  // the folder library it writes was closed
        Quitting,       // the process is ending
    };

    // A task's hold on the stick, from before its first write to after
    // its last. Move only; on destruction prefetches may start again on
    // the stick, and the ones it stopped or kept out are run again.
    class WriteScope
    {
    public:
        WriteScope() = default;
        WriteScope(WriteScope &&other) noexcept { *this = std::move(other); }
        WriteScope &operator=(WriteScope &&other) noexcept;
        ~WriteScope() { leave(); }
        WriteScope(const WriteScope &) = delete;
        WriteScope &operator=(const WriteScope &) = delete;

        Entered entered() const { return m_entered; }
        bool clear() const { return m_entered == Entered::Clear; }
        // Clear, after the stick went away and the same one came back
        // while the task waited: nobody knows what happened to it in
        // between, so the task checks what it will touch before it writes.
        bool stickCameBack() const { return m_cameBack; }
        // Since the wait ended Clear: the stick went, or the process is
        // ending. Whatever the task waits for now, it waits no longer.
        bool interrupted() const;
        // Since the wait ended Clear the stick went, whether it is back or
        // not (#619). Not a folder library closed, nor the process ending.
        bool stickWent() const;
        void leave();

    private:
        friend class PrefetchRegistry;
        WriteScope(PrefetchRegistry *registry, std::uint64_t id, Entered entered, bool cameBack)
            : m_registry(registry), m_id(id), m_entered(entered), m_cameBack(cameBack)
        {
        }
        PrefetchRegistry *m_registry = nullptr;
        std::uint64_t m_id = 0;
        Entered m_entered = Entered::Clear;
        bool m_cameBack = false;
    };

    // How long a task waits for its prefetches before it says so.
    static constexpr std::chrono::milliseconds WaitingShownAfter{2000};

    struct WaitOptions
    {
        // The task's own token: set, the wait ends with Entered::Cancelled.
        CancellationToken cancel = CancellationToken::none();
        // The strong identity (hardware or filesystem, a folder's path) of
        // the stick the task writes, taken before the task began. A stick
        // that goes while the task waits carries on only when what comes
        // back at its place has this very identity; empty, nothing that
        // comes back is trusted, and the task ends.
        std::string stickIdentity;
        // Its USB serial, where one is known: an exact copy of the stick
        // has the same strong identity, and is another one all the same
        // when both serials are known and differ (#626).
        std::string stickSerial;
        // Called on the waiting thread when the reads have not let go after
        // `waitingShownAfter`: the task says it is waiting, and for what
        // (ReadingFor, empty when nobody said). Again when that changes.
        std::function<void(const std::string &what)> onWaiting;
        std::chrono::milliseconds waitingShownAfter = WaitingShownAfter;
        // Called on the waiting thread when the stick goes away while the
        // task waits (it waits on, for the same stick to come back), and
        // when it is back and the task carries on.
        std::function<void()> onStickGone;
        std::function<void()> onStickBack;
        // The files the task will replace, asked once no read is in the
        // way and then every half second: a file another program has open,
        // or nothing. The task waits while there is one (#271). Called on
        // the waiting thread, as is `onFileHeld` when the answer changes.
        std::function<std::string()> heldFile;
        std::function<void(const std::string &file)> onFileHeld;
        // Called on the waiting thread, under the registry's lock, at the
        // moment the wait ends Clear: the task is no longer waiting from
        // here on. Must be quick and take no lock (an atomic store).
        std::function<void()> onClear;
    };

    // Called on the task's own (worker) thread, never the GUI's: it may
    // wait for as long as a prefetch keeps a file of the stick open. Woken
    // by the prefetches' release, the task's cancel, the stick going and
    // coming back, or the end of the process; a timer only asks
    // heldFile. A stick
    // that goes away while the task waits drops its prefetches (a read
    // stuck on the dead device is waited for no more), and the task waits
    // for it to come back: the same stick (options.stickIdentity) at the
    // same place, and it carries on; another stick or one that cannot be
    // told apart from another (StickGone), the same one at another place
    // (StickElsewhere), or the folder library closed (LibraryClosed), and
    // it ends. Check entered(): anything but Clear means nothing may be
    // written.
    WriteScope beginWrite(const std::string &stickRoot, const WaitOptions &options);
    WriteScope beginWrite(const std::string &stickRoot);

    // Calls `onWrite` as a task begins to write the stick `path` is on,
    // before its first write: for a page that shows what it read there.
    // Called on the task's thread, so it must be quick and only post. One
    // per owner, the last given; none once forgetWriteWatch() has returned.
    void watchWrites(const void *owner, const std::string &path, std::function<void()> onWrite);
    void forgetWriteWatch(const void *owner);
    // Whether a task writes that stick now, or waits to.
    bool writing(const std::string &path);

    // Wakes the tasks waiting, so each looks at its token again. A token
    // given as WaitOptions::cancel wakes its own task when set; this is
    // for anything else a task may wait on.
    void wakeWriters();

    // The stick at `mountPoint` went away: the tickets on it count no more
    // (a read stuck on the dead device keeps its thread, and nothing waits
    // for it), a task waiting on it waits for it to come back, and the
    // reruns owed on it are kept until it does.
    void stickGone(const std::string &mountPoint);
    // A stick appeared at `mountPoint`, its strong identity `strongId`
    // (empty: weak or none). A task writing the stick there carries on
    // when that is its own identity, and ends when it is not: another
    // stick at its place is never written, whether the task saw its own
    // go or not. A task whose stick went and is now at `mountPoint`, at
    // another place than it was, ends too. `returning`: the stick list
    // verified it as one that went away (its hardware or filesystem
    // identity): the prefetch reruns kept for the place are run;
    // otherwise they are dropped, as they were for the stick that went.
    // `serial`: its USB serial, empty when not known (WaitOptions::stickSerial).
    void stickBack(const std::string &mountPoint, const std::string &strongId, bool returning,
                   const std::string &serial = {});
    // The folder library at `mountPoint` was closed: as stickGone(), and
    // a task waiting to write it ends (LibraryClosed); nothing it kept
    // for the folder is run again.
    void libraryClosed(const std::string &mountPoint);

    // The process is ending: every waiting task ends with Quitting, and no
    // prefetch starts any more.
    void beginShutdown();

    // For tests.
    int liveTicketsForTesting();
    int owedForTesting();
    std::uint64_t admittedForTesting();
    void resetForTesting();

private:
    struct Live
    {
        std::string path;
        CancellationToken cancel;
        const void *owner = nullptr;
        std::string key;
        std::function<void()> rerun;
        // The thread that reads, once known.
        std::uint64_t thread = 0;
        std::string what;
    };
    struct Owed
    {
        std::string path;
        const void *owner = nullptr;
        std::string key;
        std::function<void()> rerun;
    };
    struct Writer
    {
        std::string root;
        std::string identity;
        std::string serial;
        std::uint64_t thread = 0;
        bool gone = false;       // away right now
        bool notIt = false;      // what came back is not the stick that went
        bool cameBack = false;   // went and came back
        bool elsewhere = false;  // went and came back at another place
        bool closed = false;     // the folder library was closed
        bool lost = false;       // went or was closed since the wait ended Clear
        bool went = false;       // went since then
        bool writes = false;     // the wait ended Clear
    };

    void releaseTicket(std::uint64_t id);
    // stickGone() and libraryClosed(): the tickets on `mountPoint` dropped
    // (returned, to cancel outside the lock), what is owed parked or,
    // `dropOwed`, forgotten.
    std::vector<CancellationToken> goneLocked(const std::string &mountPoint, bool dropOwed);
    void leaveWrite(std::uint64_t id);
    void oweLocked(const std::string &path, const void *owner, const std::string &key,
                   const std::function<void()> &rerun, bool parked);
    bool writerOnLocked(const std::string &path) const;
    // A read on the stick that the writer has to wait for: not its own.
    const Live *inTheWayLocked(const Writer &writer) const;
    static bool countsFor(const Live &live, const Writer &writer);

    static std::atomic<bool> s_readsHoldUpWrites;
    // Calls, outside m_mutex and under m_runMutex, every owed rerun `take`
    // picks.
    void runOwed(const std::function<bool(const Owed &)> &take);

    struct Watch
    {
        std::string path;
        std::function<void()> onWrite;
    };
    std::mutex m_watchMutex;  // held while one is called; never with m_mutex
    std::map<const void *, Watch> m_watches;
    std::mutex m_runMutex;  // taken before m_mutex, never after
    std::mutex m_mutex;
    std::condition_variable m_released;
    std::uint64_t m_nextId = 1;
    std::map<std::uint64_t, Live> m_live;
    std::map<std::uint64_t, Writer> m_writers;
    std::vector<Owed> m_owed;
    // Owed on a stick that went away, until it is mounted again.
    std::vector<Owed> m_parked;
    bool m_quitting = false;
    std::uint64_t m_admitted = 0;
};

}  // namespace seabass::application
