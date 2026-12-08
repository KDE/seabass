// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/playback_timeline.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <stdexcept>
#include <streambuf>
#include <system_error>
#include <utility>

#include "domain/matching_policy.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::audio
{

namespace
{

// An archive entry as the seekable stream readMp3LeadIn() takes: every
// read goes to its own place in the entry, so the tags are jumped over.
class EntryBuffer : public std::streambuf
{
public:
    explicit EntryBuffer(local::BrowsedBackupEntry entry) : m_entry(std::move(entry)) {}

protected:
    std::streamsize xsgetn(char *into, std::streamsize size) override
    {
        const auto bytes = local::readBrowsedBackupFileRange(m_entry, m_at, static_cast<std::size_t>(size));
        if (!bytes) {
            throw std::runtime_error("the archive cannot be read");  // the stream's badbit
        }
        std::copy(bytes->begin(), bytes->end(), into);
        m_at += bytes->size();
        return static_cast<std::streamsize>(bytes->size());
    }
    pos_type seekpos(pos_type to, std::ios_base::openmode) override
    {
        m_at = static_cast<std::uint64_t>(std::streamoff(to));
        return to;
    }

private:
    local::BrowsedBackupEntry m_entry;
    std::uint64_t m_at = 0;
};

}  // namespace

std::optional<domain::Mp3LeadIn> leadInOfTrack(const std::string &filePath)
{
    const std::filesystem::path path = pathFromUtf8(filePath);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (auto entry = local::browsedBackupEntryFor(path)) {
            EntryBuffer buffer(std::move(*entry));
            std::istream in(&buffer);
            return readMp3LeadIn(in);
        }
    }
    return readMp3LeadIn(filePath);
}

PlaybackShift playbackShiftFor(const std::optional<domain::Mp3LeadIn> &leadIn, bool correct, GridTimeline grid)
{
    if (!correct || !leadIn) {
        return {};
    }
    // rekordbox minus Engine: taking it off a rekordbox position gives
    // the Engine one, which is where the player hears that instant.
    const double toPlayback = -domain::engineToRekordboxOffsetMs(*leadIn);
    PlaybackShift shift;
    shift.cuesMs = toPlayback;
    shift.beatsMs = grid == GridTimeline::Rekordbox ? toPlayback : 0.0;
    return shift;
}

PlaybackShift playbackShiftFor(const std::string &filePath, GridTimeline grid)
{
    const bool correct = domain::MatchingPolicy::correctMp3CueTiming();
    if (!correct || !domain::hasMp3Extension(filePath)) {
        return {};
    }
    return playbackShiftFor(leadInOfTrack(filePath), correct, grid);
}

double cueToGridShiftMs(const std::string &filePath, GridTimeline grid)
{
    const PlaybackShift shift = playbackShiftFor(filePath, grid);
    return shift.cuesMs - shift.beatsMs;
}

std::optional<double> cueTimelineOffsetMs(const std::string &filePath)
{
    if (!domain::MatchingPolicy::correctMp3CueTiming() || !domain::hasMp3Extension(filePath)) {
        return 0.0;
    }
    const std::optional<domain::Mp3LeadIn> leadIn = leadInOfTrack(filePath);
    if (!leadIn) {
        return std::nullopt;
    }
    return domain::engineToRekordboxOffsetMs(*leadIn);
}

}  // namespace seabass::infrastructure::audio
