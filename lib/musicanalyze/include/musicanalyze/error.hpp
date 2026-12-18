// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief Why a part has no result: AnalysisError, errorString().

#pragma once

#include "musicanalyze/export.hpp"

namespace musicanalyze
{

/// Why a part of the analysis gave no result: one scheme for the grid,
/// the key, the waveform and the mix measures, each result's `error`.
/// A caller compares these, never the text errorString() gives for them.
/// May grow: a later version may add a value at the end, which is no
/// break of the binary interface, so a caller handles a value it does not
/// know (a default branch in a switch over it).
/// \since 0.8 (explicitly int since 0.12)
enum class AnalysisError : int {
    /// There is a result. It may still be empty where that is the
    /// music's doing: no beats in speech, no key without a pitch.
    None,
    /// No sample rate was given (0, or less).
    NoSampleRate,
    /// The sample rate is under the part's lowest (GridLowestSampleRateHz,
    /// KeyLowestSampleRateHz, WaveformLowestSampleRateHz).
    SampleRateTooLow,
    /// The mix measures do not take the rate: outside MixLowestSampleRateHz to
    /// MixHighestSampleRateHz, or not near a multiple of 50 Hz
    /// (isMixSampleRateSupported()).
    SampleRateUnsupported,
    /// Nothing was fed.
    NoSamples,
    /// The mix measures: under MixShortestSeconds of audio, or under
    /// MixFewestBeats beats.
    TooShort,
    /// The mix measures: over MixLongestSeconds of audio, or over the
    /// longest a MixMeter was asked to keep.
    TooLong,
    /// The mix measures: a beat's time is no number, out of reach, or
    /// before the one before it.
    GridNotUsable,
    /// The mix measures: no attack stands out on the grid.
    NoBeatFound,
    /// The mix measures: the attacks are far from the grid, or it is half
    /// a beat out (MixGridFit says by which rule).
    GridDoesNotFit,
    /// finish() was asked of an analyzer or meter that is spent: finished
    /// once already, or moved from.
    AlreadyFinished,
    /// cancel() was called, or a stop requested: the work was stopped and
    /// there is no result. \since 0.11
    Cancelled,
};

/// \brief A short English text for an error, for a log.
/// \param error The error to name.
/// \return A short lower-case text ("no sample rate", "grid does not fit");
/// an empty one for AnalysisError::None. Not for comparing, and not
/// translated: a caller that shows an error to a person words it itself.
/// \since 0.8
MUSICANALYZE_EXPORT const char *errorString(AnalysisError error);

}  // namespace musicanalyze
