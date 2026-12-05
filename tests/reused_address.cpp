// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "reused_address.hpp"

#include <atomic>
#include <cstdlib>
#include <new>

namespace
{

// The block the next delete keeps, and the block kept, waiting for an
// allocation of its size. Atomic: the binary's other threads allocate
// and free through the same two functions.
std::atomic<const void *> g_watched{nullptr};
std::atomic<void *> g_kept{nullptr};
std::atomic<std::size_t> g_keptSize{0};

void *allocate(std::size_t size)
{
    if (size == g_keptSize.load(std::memory_order_acquire)) {
        void *kept = g_kept.load(std::memory_order_acquire);
        if (kept && g_kept.compare_exchange_strong(kept, nullptr, std::memory_order_acq_rel)) {
            g_keptSize.store(0, std::memory_order_release);
            return kept;
        }
    }
    return std::malloc(size ? size : 1);
}

void release(void *block)
{
    if (!block) {
        return;
    }
    const void *watched = g_watched.load(std::memory_order_acquire);
    if (watched == block && g_watched.compare_exchange_strong(watched, nullptr, std::memory_order_acq_rel)) {
        g_kept.store(block, std::memory_order_release);
        return;
    }
    std::free(block);
}

}  // namespace

namespace seabass::testing
{

void keepBlockOnce(const void *block, std::size_t size)
{
    g_keptSize.store(size, std::memory_order_release);
    g_watched.store(block, std::memory_order_release);
}

bool blockKept()
{
    return g_kept.load(std::memory_order_acquire) != nullptr;
}

}  // namespace seabass::testing

// The replaceable forms the others (the array forms) forward to. The
// aligned forms stay the library's: they allocate and free on their own.
void *operator new(std::size_t size)
{
    if (void *block = allocate(size)) {
        return block;
    }
    throw std::bad_alloc();
}

void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
    return allocate(size);
}

void operator delete(void *block) noexcept
{
    release(block);
}

void operator delete(void *block, std::size_t) noexcept
{
    release(block);
}

void operator delete(void *block, const std::nothrow_t &) noexcept
{
    release(block);
}
