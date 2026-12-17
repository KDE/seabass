// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/error.hpp"

namespace musicanalyze
{

const char *errorString(AnalysisError error)
{
    switch (error) {
    case AnalysisError::None:
        return "";
    case AnalysisError::NoSampleRate:
        return "no sample rate";
    case AnalysisError::SampleRateTooLow:
        return "the sample rate is too low";
    case AnalysisError::SampleRateUnsupported:
        return "unsupported sample rate";
    case AnalysisError::NoSamples:
        return "no samples";
    case AnalysisError::TooShort:
        return "too short";
    case AnalysisError::TooLong:
        return "too long";
    case AnalysisError::GridNotUsable:
        return "grid not usable";
    case AnalysisError::NoBeatFound:
        return "no beat found";
    case AnalysisError::GridDoesNotFit:
        return "grid does not fit";
    case AnalysisError::AlreadyFinished:
        return "already finished";
    case AnalysisError::Cancelled:
        return "cancelled";
    }
    return "unknown error";
}

}  // namespace musicanalyze
