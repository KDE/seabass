// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#pragma once

// The transform the grid and the key share (a power of two long, in
// place), and the pair of values it and the grid's filters work with.
// Not part of what the library offers: its own sources only.

#include <algorithm>
#include <cassert>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <vector>

namespace musicanalyze::internal
{

// Two values worked on as one: the bands are filtered side by side, the
// butterflies of a transform done two at a time and Key 3's network
// convolved two bands at a time, two values to an instruction where the
// processor has them (SSE2, NEON). Each of the two
// is worked out exactly as it would be alone, so nothing changes in any
// value. Where the compiler has no such type, a pair of doubles
// with the same arithmetic.
#if defined(__GNUC__) || defined(__clang__)
using Pair = double __attribute__((vector_size(16)));
#else
struct Pair
{
    double first;
    double second;
};
inline Pair operator*(Pair a, Pair b)
{
    return {a.first * b.first, a.second * b.second};
}
inline Pair operator+(Pair a, Pair b)
{
    return {a.first + b.first, a.second + b.second};
}
inline Pair operator-(Pair a, Pair b)
{
    return {a.first - b.first, a.second - b.second};
}
#endif

inline Pair pairAt(const double *from)
{
    Pair pair;
    std::memcpy(&pair, from, sizeof pair);
    return pair;
}
inline void putPair(double *to, Pair pair)
{
    std::memcpy(to, &pair, sizeof pair);
}

// What a transform of one length and one direction is done with: the
// twiddles, real parts and imaginary parts apart, and the order the
// butterflies want the values in (value i of it is value order[i] of
// what is transformed).
//
// A stage of butterflies `half` apart has `half` twiddles. The stages
// under `ownRows` apart have theirs in a row of their own, from index
// half - 1 on, read one after the other. The longer stages read every
// so-many-th of the longest stage's row, which starts at `longestAt`. A
// transform as long as those done again and again (rowsForAll) gives
// every stage its own row; the one long transform of a whole track only
// the close stages, since a row for each would hold as much again as the
// longest does.
struct Twiddles
{
    std::size_t length = 0;
    bool inverse = false;
    std::size_t ownRows = 0;
    std::size_t longestAt = 0;
    std::vector<double> re;
    std::vector<double> im;
    std::vector<std::uint32_t> order;
};

// The stages of a transform that are done a piece of the values at a
// time (see transformRows()), and so the least that have rows of their
// own.
constexpr std::size_t TransformPieceValues = 1024;

// Makes `twiddles` those of a transform of n values that way. Every
// twiddle is worked out from its angle (one built by repeated
// multiplication drifts), once: the shorter stages take every
// so-many-th of the longest one's.
inline void prepare(Twiddles &twiddles, std::size_t n, bool inverse, bool rowsForAll)
{
    const std::size_t longest = n / 2;
    const std::size_t ownRows = rowsForAll ? n : std::min(n, TransformPieceValues);
    if (twiddles.length == n && twiddles.inverse == inverse && twiddles.ownRows == ownRows) {
        return;
    }
    const bool sameOrder = twiddles.length == n;
    twiddles.length = n;
    twiddles.inverse = inverse;
    twiddles.ownRows = ownRows;
    // The longest stage's row is its own row where every stage has one,
    // and comes after the close stages' rows where not.
    twiddles.longestAt = std::min(ownRows, longest) - 1;
    twiddles.re.resize(twiddles.longestAt + longest);
    twiddles.im.resize(twiddles.longestAt + longest);
    const double sign = inverse ? 1.0 : -1.0;
    for (std::size_t k = 0; k < longest; ++k) {
        const std::complex<double> value =
            std::polar(1.0, sign * 2.0 * std::numbers::pi * static_cast<double>(k) / static_cast<double>(n));
        twiddles.re[twiddles.longestAt + k] = value.real();
        twiddles.im[twiddles.longestAt + k] = value.imag();
    }
    for (std::size_t half = 1; half < std::min(ownRows, longest); half <<= 1) {
        const std::size_t stride = longest / half;
        for (std::size_t k = 0; k < half; ++k) {
            twiddles.re[half - 1 + k] = twiddles.re[twiddles.longestAt + k * stride];
            twiddles.im[half - 1 + k] = twiddles.im[twiddles.longestAt + k * stride];
        }
    }
    if (sameOrder) {
        return;
    }
    // Counting with the bits the other way round. Worked out once and
    // kept: found again for every value of every transform, it took
    // more of a transform's time than its arithmetic did (a guess a bit
    // that the processor gets wrong half the time).
    twiddles.order.resize(n);
    for (std::size_t i = 0, j = 0; i < n; ++i) {
        twiddles.order[i] = static_cast<std::uint32_t>(j);
        std::size_t bit = n >> 1;
        for (; bit != 0 && (j & bit) != 0; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
    }
}

// The stages of a transform whose butterflies are `fromHalf` apart and
// more, up to those of pieces `upTo` long, over `n` values in the order
// the butterflies want them.
inline void stages(double *re, double *im, std::size_t n, std::size_t fromHalf, std::size_t upTo, const Twiddles &twiddles)
{
    for (std::size_t half = fromHalf; half < upTo; half <<= 1) {
        const bool ownRow = half < twiddles.ownRows;
        const std::size_t stride = ownRow ? 1 : twiddles.length / 2 / half;
        const double *const wr = twiddles.re.data() + (ownRow ? half - 1 : twiddles.longestAt);
        const double *const wi = twiddles.im.data() + (ownRow ? half - 1 : twiddles.longestAt);
        for (std::size_t start = 0; start < n; start += 2 * half) {
            double *const ar = re + start;
            double *const ai = im + start;
            double *const br = ar + half;
            double *const bi = ai + half;
            if (half == 1) {
                const double tr = wr[0] * br[0] - wi[0] * bi[0];
                const double ti = wr[0] * bi[0] + wi[0] * br[0];
                br[0] = ar[0] - tr;
                bi[0] = ai[0] - ti;
                ar[0] += tr;
                ai[0] += ti;
                continue;
            }
            for (std::size_t k = 0; k < half; k += 2) {
                const Pair lowRe = pairAt(ar + k);
                const Pair lowIm = pairAt(ai + k);
                const Pair highRe = pairAt(br + k);
                const Pair highIm = pairAt(bi + k);
                const Pair turnRe = ownRow ? pairAt(wr + k) : Pair{wr[k * stride], wr[(k + 1) * stride]};
                const Pair turnIm = ownRow ? pairAt(wi + k) : Pair{wi[k * stride], wi[(k + 1) * stride]};
                const Pair tr = turnRe * highRe - turnIm * highIm;
                const Pair ti = turnRe * highIm + turnIm * highRe;
                putPair(br + k, lowRe - tr);
                putPair(bi + k, lowIm - ti);
                putPair(ar + k, lowRe + tr);
                putPair(ai + k, lowIm + ti);
            }
        }
    }
}

// Every stage of a transform, over n values in the order the butterflies
// want them (Twiddles::order), real and imaginary parts in rows.
//
// The stages whose butterflies are close together are done a piece
// of the values at a time, all of them on one piece before the next:
// a piece stays in the processor's nearest memory for as long as it
// is worked on, where a stage at a time over all the values fetches
// every one of them from further away for every stage. No butterfly
// of such a stage reaches out of its piece, so each still gets what
// the stages before it made of its two values.
inline void transformRows(double *re, double *im, std::size_t n, const Twiddles &twiddles)
{
    const std::size_t piece = std::min(n, TransformPieceValues);
    for (std::size_t from = 0; from < n; from += piece) {
        stages(re + from, im + from, piece, 1, piece, twiddles);
    }
    stages(re, im, n, piece, n, twiddles);
}

// `values` in the order the butterflies want them (Twiddles::order).
inline std::vector<double> inButterflyOrder(const std::vector<double> &values, const Twiddles &twiddles)
{
    std::vector<double> ordered(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        ordered[i] = values[twiddles.order[i]];
    }
    return ordered;
}

// transformRows() of n real values, where only the values from `lowest`
// up to (not including) `highest` are wanted: value i of what is
// transformed is samples[order[i]] * window[i] (the window already in
// the butterflies' order, see inButterflyOrder()), the imaginary
// parts none. Every value wanted comes out exactly as transformRows()
// makes it, with the same arithmetic in the same order: the first stage
// is done with the samples as they are windowed, its imaginary parts
// the zeros they would be, and of the stages whose pieces are longer
// than `highest`, only the butterflies that a wanted value comes from.
// What is not wanted is left as it may be.
//
// Asks for: `n` a power of two, 2 at the least, and `twiddles` prepared
// for it; 0 <= lowest < highest <= n / 2 + 1; `samples` with n values
// readable from it (in any order: `order` reaches all of them),
// `window`, `re` and `im` n long.
inline void transformRealRows(const double *samples, const double *window, double *re, double *im, std::size_t n, const Twiddles &twiddles,
                              std::size_t lowest, std::size_t highest)
{
    assert(n >= 2 && (n & (n - 1)) == 0);
    assert(twiddles.order.size() == n);
    assert(lowest < highest && highest <= n / 2 + 1);
    const std::uint32_t *const order = twiddles.order.data();
    const double wr = twiddles.re[0];
    const double wi = twiddles.im[0];
    for (std::size_t i = 0; i < n; i += 2) {
        const double ar = samples[order[i]] * window[i];
        const double br = samples[order[i + 1]] * window[i + 1];
        const double tr = wr * br - wi * 0.0;
        const double ti = wr * 0.0 + wi * br;
        re[i + 1] = ar - tr;
        im[i + 1] = 0.0 - ti;
        re[i] = ar + tr;
        im[i] = 0.0 + ti;
    }
    const std::size_t piece = std::min(n, TransformPieceValues);
    for (std::size_t from = 0; from < n; from += piece) {
        stages(re + from, im + from, piece, 2, piece, twiddles);
    }
    for (std::size_t half = piece; half < n; half <<= 1) {
        if (2 * half < highest) {
            stages(re, im, n, half, 2 * half, twiddles);
            continue;
        }
        // A piece 2 * half long holds the wanted values at lowest to
        // highest; a butterfly k makes those at k and k + half of it.
        // Which k, as up to two runs, even where they start and end
        // (the butterflies go two at a time).
        std::size_t runs[2][2] = {{0, 0}, {0, 0}};
        if (highest <= half) {
            runs[0][0] = lowest;
            runs[0][1] = highest;
        } else if (lowest >= half) {
            runs[0][0] = lowest - half;
            runs[0][1] = highest - half;
        } else if (highest - half >= lowest) {
            runs[0][0] = 0;
            runs[0][1] = half;
        } else {
            runs[0][0] = 0;
            runs[0][1] = highest - half;
            runs[1][0] = lowest;
            runs[1][1] = half;
        }
        for (auto &run : runs) {
            run[0] &= ~std::size_t(1);
            run[1] = std::min(half, (run[1] + 1) & ~std::size_t(1));
        }
        if (runs[1][1] > runs[1][0] && runs[0][1] >= runs[1][0]) {
            runs[0][1] = runs[1][1];
            runs[1][0] = runs[1][1] = 0;
        }
        const bool ownRow = half < twiddles.ownRows;
        const std::size_t stride = ownRow ? 1 : twiddles.length / 2 / half;
        const double *const twr = twiddles.re.data() + (ownRow ? half - 1 : twiddles.longestAt);
        const double *const twi = twiddles.im.data() + (ownRow ? half - 1 : twiddles.longestAt);
        for (std::size_t start = 0; start < n; start += 2 * half) {
            double *const ar = re + start;
            double *const ai = im + start;
            double *const br = ar + half;
            double *const bi = ai + half;
            for (const auto &run : runs) {
                for (std::size_t k = run[0]; k < run[1]; k += 2) {
                    const Pair lowRe = pairAt(ar + k);
                    const Pair lowIm = pairAt(ai + k);
                    const Pair highRe = pairAt(br + k);
                    const Pair highIm = pairAt(bi + k);
                    const Pair turnRe = ownRow ? pairAt(twr + k) : Pair{twr[k * stride], twr[(k + 1) * stride]};
                    const Pair turnIm = ownRow ? pairAt(twi + k) : Pair{twi[k * stride], twi[(k + 1) * stride]};
                    const Pair tr = turnRe * highRe - turnIm * highIm;
                    const Pair ti = turnRe * highIm + turnIm * highRe;
                    putPair(br + k, lowRe - tr);
                    putPair(bi + k, lowIm - ti);
                    putPair(ar + k, lowRe + tr);
                    putPair(ai + k, lowIm + ti);
                }
            }
        }
    }
}

}  // namespace musicanalyze::internal
