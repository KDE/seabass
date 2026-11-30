// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace seabass::infrastructure::audio
{
struct DecodeDamage;
}

namespace seabass::gui
{

// A track whose audio file is damaged is analysed from the part that can
// be read, as before, and Seabass says so: the rule for when (from what the
// decode met, infrastructure::audio::DecodeDamage) and the words, kept here
// in one place for the import, Analyse again, their save and the import
// tool.
//
// The thresholds were checked against the decodes of a real library of
// 2,832 files (1,601 MP3, 163 M4A, 1,068 FLAC): every stated length was
// exact; without damage a FLAC decoded exactly its stated length, an M4A
// ten frames more, an MP3 0.026 to 0.051 s less, nothing beyond 0.1 s.
// Two files had damage, one packet each: one at 102.7 s with 230 s
// decoded after it (said by the first clause below), one at 253.2 s with
// nothing after it and 82.85 s short of its exact length (said by the
// second). A junk tail or a cut last frame did not occur there; the
// generated ones in decode_damage_test say nothing.
//
// Damage followed by more than this much decoded audio: everything after
// it is earlier than in the file, by an amount a player's decoder need not
// share, so the grid after it cannot be trusted. Damage with no more than
// this after its last packet is damage at the end of the decode.
inline constexpr double DamagedAudioFollowedBySeconds = 1.0;
// Decoded audio shorter than the container's EXACT stated length by more
// than this: the decode ended before the end of the audio (a FLAC whose
// decoder stops at a broken frame without an error says nothing else).
inline constexpr double DamagedAudioEndedEarlySeconds = 1.0;
// A stated length that is an estimate (an MP3 without a length header,
// from its bit rate) is believed only far off: a decode that ended at its
// damage and is short of the estimate by more than both of these ended
// early. An estimate is not off by that much; a junk tail or a cut last
// frame ends at damage too, but within a fraction of a second of the
// stated length, so it says nothing.
inline constexpr double DamagedAudioEndedEarlyOfEstimateSeconds = 10.0;
inline constexpr double DamagedAudioEndedEarlyOfEstimateShare = 0.05;

// What is said of one track: either or both.
struct DamagedAudio
{
    // Damage with audio decoded after it: from here on the grid may be off.
    std::optional<double> damagedAtSeconds;
    // The decode ended here, before the end of the audio: analysed up to
    // here.
    std::optional<double> unreadableFromSeconds;

    bool operator==(const DamagedAudio &) const = default;
};

// The rule: what is worth saying of a decode, std::nullopt for nothing.
// "Damaged at" the first damage when more than DamagedAudioFollowedBySeconds
// decoded after it. "Unreadable from" the decoded end when the decode
// stopped on an error, when it is more than DamagedAudioEndedEarlySeconds
// short of an exact stated length, or when it ended at its damage and is
// far short of an estimated one (DamagedAudioEndedEarlyOfEstimate*).
// Nothing for damage at the very end alone (nothing after it is shifted)
// that leaves the decode about as long as stated, and nothing for a decode
// short of an estimate without damage at its end. A decode that stopped
// on an error reaches the person only where the analysis was made of what
// was read (analyseSourceForImport(): the decoder gave up on too much
// damage, after enough audio). Unknown damage (Qt Multimedia's decoder)
// never gets here: the caller has no DecodeDamage then, and says nothing
// either.
std::optional<DamagedAudio> damagedAudioFrom(const infrastructure::audio::DecodeDamage &damage);

// A time in the track as a DJ reads it: "1:42", "1:02:03" past an hour.
std::string damagedAudioClock(double seconds);

// The words for one track, beside its name: "audio damaged at 1:42: the
// beat grid after it may be off", "audio unreadable from 4:13: analysed up
// to there", both joined where both hold.
std::string damagedAudioWords(const DamagedAudio &damaged);

// Why Analyse again leaves a track unreadable from some point as it was:
// "audio unreadable from 4:13: left as it was". Nothing is said of the
// analysis it keeps, which may itself be of the readable part (a track
// imported from the damaged file). For a `damaged` with
// unreadableFromSeconds.
std::string damagedAudioLeftAsItWas(const DamagedAudio &damaged);

// The counted note of one operation: "One track has damaged audio;
// analysed from the readable part." Empty for 0.
std::string damagedAudioNote(int tracks);

// What is said of a track as the analysis ledger keeps it with its
// analysis (analysis_ledger_file.hpp, damagedAudio), for the track's
// details: the field for a decode that could tell (`damaged` none: "-"),
// in whole ms, cut and not rounded as the words are.
std::string damagedAudioLedgerField(const std::optional<DamagedAudio> &damaged);
// The field read back; none for "-", "?" (unknown) and anything else.
std::optional<DamagedAudio> damagedAudioFromLedgerField(std::string_view field);

// The per-track words as a sentence of their own, for the track's
// details: "Audio damaged at 1:42: the beat grid after it may be off."
std::string damagedAudioSentence(const DamagedAudio &damaged);

// One track the note counts, by its file, with damagedAudioWords().
struct DamagedTrack
{
    std::string sourceFile;
    std::string said;
};

}  // namespace seabass::gui
