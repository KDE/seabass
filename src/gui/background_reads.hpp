// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/running_reads.hpp"

namespace seabass::gui
{

// The reads of a stick's libraries that no page asked for: the stick
// list's badge, the backup advice, the cache's reading ahead. A save that
// met one failed with "database is locked" (#639), so a write to the stick
// stops them, waits until they are over, and none starts until it is done.
// A read stopped or refused that way is asked for again afterwards.
//
// Free of Qt, as the catalog cache is. Never destroyed, since a read let
// go of may outlive every static there is.
class BackgroundReads
{
    struct Reader
    {
        std::uint64_t ticket = 0;
        std::string root;
        application::CancellationToken cancel;
        const void *owner = nullptr;
    };
    struct Writer
    {
        std::string root;
        std::vector<const void *> stopped;  // the owners of the reads it stopped or refused
        bool stickGone = false;
    };

public:
    static BackgroundReads &instance()
    {
        static BackgroundReads *reads = new BackgroundReads();
        return *reads;
    }

    // One read, on the thread that makes it, for as long as it has the
    // libraries open. `cancel` is what the read listens to. Throws
    // OperationCancelled while the stick is written to. `owner` is told
    // when a read of its was stopped or refused (onReadAgain()).
    class Read
    {
    public:
        Read(const std::string &stickRoot, application::CancellationToken cancel, const void *owner)
        {
            BackgroundReads &all = instance();
            std::lock_guard<std::mutex> lock(all.m_mutex);
            for (Writer &writer : all.m_writers) {
                if (sameStick(writer.root, stickRoot)) {
                    writer.stopped.push_back(owner);
                    throw application::OperationCancelled();
                }
            }
            m_ticket = ++all.m_lastTicket;
            all.m_reads.push_back(Reader{m_ticket, stickRoot, std::move(cancel), owner});
        }
        ~Read()
        {
            BackgroundReads &all = instance();
            {
                std::lock_guard<std::mutex> lock(all.m_mutex);
                all.m_reads.remove_if([this](const Reader &reader) { return reader.ticket == m_ticket; });
            }
            all.m_changed.notify_all();
        }
        Read(const Read &) = delete;
        Read &operator=(const Read &) = delete;

    private:
        std::uint64_t m_ticket = 0;
    };

    // Held by a write from before its first byte to after its last, on the
    // write's own thread: the constructor waits for the reads to end.
    // Throws OperationCancelled when `cancel` is, and an error to show when
    // the stick goes or Seabass quits meanwhile.
    class Pause
    {
    public:
        explicit Pause(const std::string &stickRoot,
                       const application::CancellationToken &cancel = application::CancellationToken::none())
        {
            BackgroundReads &all = instance();
            std::unique_lock<std::mutex> lock(all.m_mutex);
            m_writer = all.m_writers.insert(all.m_writers.end(), Writer{stickRoot, {}, false});
            for (Reader &reader : all.m_reads) {
                if (sameStick(reader.root, stickRoot)) {
                    reader.cancel.cancel();
                    m_writer->stopped.push_back(reader.owner);
                }
            }
            std::optional<std::chrono::steady_clock::time_point> quitting;
            while (std::any_of(all.m_reads.begin(), all.m_reads.end(),
                               [&](const Reader &reader) { return sameStick(reader.root, stickRoot); })) {
                all.m_changed.wait_for(lock, std::chrono::milliseconds(50));
                const auto now = std::chrono::steady_clock::now();
                if (!quitting && RunningReads::instance().shuttingDown()) {
                    quitting = now;
                }
                if (m_writer->stickGone || cancel.cancelled() || (quitting && now - *quitting > QuitGrace)) {
                    break;
                }
            }
            const bool gone = m_writer->stickGone;
            const bool stillRead = std::any_of(all.m_reads.begin(), all.m_reads.end(), [&](const Reader &reader) {
                return sameStick(reader.root, stickRoot);
            });
            if (!gone && !stillRead) {
                return;
            }
            lock.unlock();
            end();
            if (gone) {
                throw std::runtime_error("The stick was taken out before anything was written to it. Put it back in, "
                                         "and try again.");
            }
            if (cancel.cancelled()) {
                throw application::OperationCancelled();
            }
            throw std::runtime_error("Seabass is quitting, and nothing was written to the stick. Start it again, and "
                                     "try again.");
        }
        ~Pause() { end(); }
        Pause(const Pause &) = delete;
        Pause &operator=(const Pause &) = delete;

    private:
        void end()
        {
            BackgroundReads &all = instance();
            std::string root;
            std::vector<const void *> stopped;
            {
                std::lock_guard<std::mutex> lock(all.m_mutex);
                if (m_ended) {
                    return;
                }
                m_ended = true;
                root = m_writer->root;
                stopped = std::move(m_writer->stopped);
                all.m_writers.erase(m_writer);
            }
            std::lock_guard<std::mutex> lock(all.m_ownersMutex);
            for (const auto &[owner, again] : all.m_owners) {
                if (std::find(stopped.begin(), stopped.end(), owner) != stopped.end()) {
                    again(root);
                }
            }
        }

        std::list<Writer>::iterator m_writer;
        bool m_ended = false;
    };

    // The stick was pulled: a write that waits for its reads gives up, and
    // a read stuck on it is nobody's any more, so the next write to that
    // stick does not wait for it.
    void stickGone(const std::string &mountPoint)
    {
        if (mountPoint.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_reads.remove_if([&](const Reader &reader) { return sameStick(reader.root, mountPoint); });
            for (Writer &writer : m_writers) {
                writer.stickGone = writer.stickGone || sameStick(writer.root, mountPoint);
            }
        }
        m_changed.notify_all();
    }

    // `again` runs on the write's thread, with the stick's root, once a
    // write that stopped a read of `owner` is over. `owner` takes it back
    // with forget() before it goes, which waits for a running call.
    void onReadAgain(const void *owner, std::function<void(const std::string &)> again)
    {
        std::lock_guard<std::mutex> lock(m_ownersMutex);
        m_owners.emplace_back(owner, std::move(again));
    }
    void forget(const void *owner)
    {
        std::lock_guard<std::mutex> lock(m_ownersMutex);
        std::erase_if(m_owners, [owner](const auto &known) { return known.first == owner; });
    }

private:
    // How long a write goes on waiting once Seabass is quitting: a read
    // that listens has ended long before.
    static constexpr std::chrono::milliseconds QuitGrace{2000};

    BackgroundReads() = default;
    static bool sameStick(const std::string &a, const std::string &b)
    {
        return application::pathIsAtOrUnder(a, b) || application::pathIsAtOrUnder(b, a);
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::uint64_t m_lastTicket = 0;
    std::list<Reader> m_reads;
    std::list<Writer> m_writers;
    std::mutex m_ownersMutex;
    std::vector<std::pair<const void *, std::function<void(const std::string &)>>> m_owners;
};

}  // namespace seabass::gui
