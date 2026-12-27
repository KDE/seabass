// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <map>
#include <memory>
#include <string>

#include "application/use_cases/compared_library.hpp"
#include "domain/track.hpp"

namespace seabass::infrastructure
{

namespace rekordbox
{
class AnlzByteSource;
}

namespace local
{

// The beat grid and the waveforms of a stick's rows as digests, to tell
// whether the backup stick has the same (#348). They go into the note of what
// both had in common, so what they are taken of must not change lightly.
//
// "None" (an empty digest) is said only of what was looked at and is not
// there. A file or record that is there and cannot be followed is unread.

// A DeviceLibrary's or a OneLibrary's rows: the PQTZ section of the .DAT, and
// the bodies of the waveform sections of the .DAT and the .EXT, with the
// overview at the end of the .2EX. The .2EX is not read whole: it is a read
// of 180 KB more a track, and its waveforms come from one analysis with that
// overview. Both libraries name the same files: each is read once.
class AnalysisFileDigests
{
public:
    explicit AnalysisFileDigests(const std::string &pioneerRoot);
    explicit AnalysisFileDigests(std::shared_ptr<rekordbox::AnlzByteSource> source);

    application::RowAnalysis of(const domain::Track &row);

private:
    std::shared_ptr<rekordbox::AnlzByteSource> m_source;
    std::map<std::string, application::RowAnalysis> m_known;
};

// An Engine library's rows: beatData and overviewWaveFormData as inflated, so
// that another program's compression of the same record is no difference. A
// library that cannot be opened makes every row unread.
class EngineAnalysisDigests
{
public:
    explicit EngineAnalysisDigests(const std::string &engineLibraryPath);
    ~EngineAnalysisDigests();
    EngineAnalysisDigests(const EngineAnalysisDigests &) = delete;
    EngineAnalysisDigests &operator=(const EngineAnalysisDigests &) = delete;

    application::RowAnalysis of(const domain::Track &row);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace local

}  // namespace seabass::infrastructure
