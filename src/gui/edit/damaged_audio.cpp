// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/damaged_audio.hpp"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"

namespace seabass::gui
{

std::optional<DamagedAudio> damagedAudioFrom(const infrastructure::audio::DecodeDamage &damage)
{
    if (damage.sampleRate <= 0) {
        return std::nullopt;
    }
    const double rate = static_cast<double>(damage.sampleRate);
    DamagedAudio said;
    // Measured from the first damage: everything decoded after it is
    // shifted. A count at the very end alone has nothing after it.
    if (damage.damagedPackets > 0 && damage.decodedFrames > damage.firstDamageAtFrame
        && static_cast<double>(damage.decodedFrames - damage.firstDamageAtFrame) / rate
               > DamagedAudioFollowedBySeconds) {
        said.damagedAtSeconds = static_cast<double>(damage.firstDamageAtFrame) / rate;
    }
    // A decode that stopped on an error ended early whatever the container
    // says; one without an error only against an exact statement, never an
    // estimate from the bit rate.
    const bool shortOfExact = damage.statedExact && damage.statedFrames > damage.decodedFrames
                              && static_cast<double>(damage.statedFrames - damage.decodedFrames) / rate
                                     > DamagedAudioEndedEarlySeconds;
    // A decode that ended at its damage: the reader notes a damaged
    // packet's place as the frames handed out before it, so where nothing
    // decoded after the last one the two are equal; a decoder that still
    // gives a frame it held (one block) stays within the same second
    // clause 1 calls the end. Against an estimated length only when far
    // short, by seconds and by share both.
    const bool endedAtDamage = damage.damagedPackets > 0 && damage.decodedFrames >= damage.lastDamageAtFrame
                               && static_cast<double>(damage.decodedFrames - damage.lastDamageAtFrame) / rate
                                      <= DamagedAudioFollowedBySeconds;
    const double shortBy = damage.statedFrames > damage.decodedFrames
                               ? static_cast<double>(damage.statedFrames - damage.decodedFrames) / rate
                               : 0.0;
    const bool farShortOfEstimate = !damage.statedExact && damage.statedFrames > 0 && endedAtDamage
                                    && shortBy > DamagedAudioEndedEarlyOfEstimateSeconds
                                    && shortBy > DamagedAudioEndedEarlyOfEstimateShare
                                                     * (static_cast<double>(damage.statedFrames) / rate);
    if (damage.stoppedOnError || shortOfExact || farShortOfEstimate) {
        said.unreadableFromSeconds = static_cast<double>(damage.decodedFrames) / rate;
    }
    if (!said.damagedAtSeconds && !said.unreadableFromSeconds) {
        return std::nullopt;
    }
    return said;
}

std::string damagedAudioClock(double seconds)
{
    // Whole seconds, cut and not rounded: "damaged at 1:42" is never
    // after the place.
    const long long whole = seconds > 0.0 ? static_cast<long long>(std::floor(seconds)) : 0;
    char text[32];
    if (whole >= 3600) {
        std::snprintf(text, sizeof text, "%lld:%02lld:%02lld", whole / 3600, (whole / 60) % 60, whole % 60);
    } else {
        std::snprintf(text, sizeof text, "%lld:%02lld", whole / 60, whole % 60);
    }
    return text;
}

std::string damagedAudioWords(const DamagedAudio &damaged)
{
    std::string words;
    if (damaged.damagedAtSeconds) {
        words = "audio damaged at " + damagedAudioClock(*damaged.damagedAtSeconds)
                + ": the beat grid after it may be off";
    }
    if (damaged.unreadableFromSeconds) {
        words += (words.empty() ? "" : "; ") + std::string("audio unreadable from ")
                 + damagedAudioClock(*damaged.unreadableFromSeconds) + ": analysed up to there";
    }
    return words;
}

std::string damagedAudioLedgerField(const std::optional<DamagedAudio> &damaged)
{
    infrastructure::local::LedgerDamagedAudio field;
    const auto ms = [](double seconds) { return static_cast<std::int64_t>(std::floor(seconds * 1000.0)); };
    if (damaged && damaged->damagedAtSeconds) {
        field.damagedAtMs = ms(*damaged->damagedAtSeconds);
    }
    if (damaged && damaged->unreadableFromSeconds) {
        field.unreadableFromMs = ms(*damaged->unreadableFromSeconds);
    }
    return infrastructure::local::formatLedgerDamagedAudio(field);
}

std::optional<DamagedAudio> damagedAudioFromLedgerField(std::string_view field)
{
    const std::optional<infrastructure::local::LedgerDamagedAudio> read =
        infrastructure::local::parseLedgerDamagedAudio(field);
    if (!read || (!read->damagedAtMs && !read->unreadableFromMs)) {
        return std::nullopt;
    }
    DamagedAudio damaged;
    if (read->damagedAtMs) {
        damaged.damagedAtSeconds = static_cast<double>(*read->damagedAtMs) / 1000.0;
    }
    if (read->unreadableFromMs) {
        damaged.unreadableFromSeconds = static_cast<double>(*read->unreadableFromMs) / 1000.0;
    }
    return damaged;
}

std::string damagedAudioSentence(const DamagedAudio &damaged)
{
    std::string words = damagedAudioWords(damaged);
    if (words.empty()) {
        return words;
    }
    words.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(words.front())));
    return words + ".";
}

std::string damagedAudioLeftAsItWas(const DamagedAudio &damaged)
{
    return "audio unreadable from " + damagedAudioClock(damaged.unreadableFromSeconds.value_or(0.0))
           + ": left as it was, so its analysis still covers the whole track";
}

std::string damagedAudioNote(int tracks)
{
    if (tracks <= 0) {
        return {};
    }
    if (tracks == 1) {
        return "One track has damaged audio; analysed from the readable part.";
    }
    return std::to_string(tracks) + " tracks have damaged audio; analysed from the readable part.";
}

}  // namespace seabass::gui
