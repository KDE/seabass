// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The grid's transform cache, one per thread: CachePolicy, releaseThreadCache(), threadCacheBytes().

#pragma once

#include <cstddef>

#include "musicanalyze/export.hpp"

namespace musicanalyze
{

/// \brief What a grid analyzer does with its thread's transform cache when
/// it is done.
///
/// The grid's Fourier transforms keep their twiddles and their work room
/// from call to call, one cache per thread (see the main page): about
/// 0.9 MB once a thread has analyzed a grid, allocated at the first
/// transform and grown to the largest one asked for, never more than
/// about 1.8 MB. Kept, the next track on the same thread starts with it;
/// let go of, the next one builds it again, which costs a few
/// milliseconds a track (some 12 million instructions, under a
/// thousandth of an analysis). Built with MUSICANALYZE_SMALL_CACHE, nothing
/// is kept even within a track: every transform builds its tables again,
/// which costs some 5 percent more work an analysis. A choice of one, not
/// flags: the two cannot be combined.
/// May grow: a later version may add a value at the end, which is no
/// break of the binary interface, so a caller handles a value it does not
/// know (a default branch in a switch over it).
/// \since 0.11 (explicitly int since 0.12)
enum class CachePolicy : int {
    /// The cache stays with the thread for the next track, until
    /// releaseThreadCache() or the thread's end. The default.
    KeepForThread,
    /// finish() lets go of the cache of the thread it runs on as it
    /// returns, also where it returns an error. A thread that only fed
    /// keeps its own cache: release it there with releaseThreadCache().
    ReleaseWhenFinished,
};

/// \brief Lets go of the calling thread's transform cache now.
///
/// For a thread that is done with grids but lives on, a pool's worker
/// say. The next transform on the thread builds it again. Not to be
/// called from inside a feed() or finish() on the same thread (it cannot
/// be: neither calls back into the caller).
/// \since 0.11
MUSICANALYZE_EXPORT void releaseThreadCache() noexcept;

/// \brief What the calling thread's transform cache holds.
/// \return The bytes held by the cache's arrays (their capacity, not the
/// little each takes to describe it); 0 on a thread that has not
/// transformed since its start or since releaseThreadCache(). Never an
/// error.
/// \since 0.11
MUSICANALYZE_EXPORT std::size_t threadCacheBytes() noexcept;

}  // namespace musicanalyze
