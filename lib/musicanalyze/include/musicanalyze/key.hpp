// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The musical key of a track: MusicalKey, KeyAnalysis, keyFromSamples(), KeyAnalyzer.

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "musicanalyze/error.hpp"

namespace musicanalyze
{

/// A musical key: the tonic as a pitch class (0 is C, 1 is D flat, up to
/// 11, B) and whether it is minor.
struct MusicalKey
{
    /// The tonic as a pitch class: 0 is C, 1 is D flat, up to 11, B.
    int tonic = 0;
    /// Whether the key is minor.
    bool minor = false;
    /// Equal when tonic and minor are.
    bool operator==(const MusicalKey &other) const = default;
};

/// \brief The key as rekordbox spells it.
/// \param key The key to spell.
/// \return "C", "Db", "F#m", "Bbm": flats but for F sharp, as in the
/// libraries the references were read from.
/// \since 0.1
std::string keyName(MusicalKey key);

/// The lowest sample rate a key is read at: under it the top of the five
/// octaves would be missing or folded. No file a DJ plays is sampled that
/// low.
constexpr int KeyLowestSampleRateHz = 8000;

/// What the key analyzer read of a track: the key, how sure of it, and
/// why there is none.
struct KeyAnalysis
{
    /// Empty when no key could be read: audio shorter than one frame (a
    /// second to a second and a half, by the sample rate), or nothing
    /// with a pitch in it.
    std::optional<MusicalKey> key;
    /// How far the best key's score is above the second best's: larger is
    /// surer. Not a probability; for telling a clear case from a close one.
    double margin = 0.0;
    /// Why there is no key, where that is not the music's doing:
    /// NoSamples, NoSampleRate, SampleRateTooLow (under
    /// KeyLowestSampleRateHz), or AlreadyFinished from a spent
    /// KeyAnalyzer.
    AnalysisError error = AnalysisError::None;

    /// \brief Whether the key was looked for.
    /// \return True where `error` is AnalysisError::None; `key` may still
    /// be empty.
    /// \since 0.8
    bool isValid() const { return error == AnalysisError::None; }
};

/// \brief The musical key of a track.
/// \param samples Mono audio, full scale 1.0; read once and not kept. No
/// samples is an error.
/// \param sampleRateHz The rate of `samples`, in Hz; under
/// KeyLowestSampleRateHz is an error.
/// \return The key read; `error` says so where there are no samples, no
/// sample rate, or one under KeyLowestSampleRateHz. Audio too short to
/// fill one frame, or with no pitch in it, is no error: `key` is empty.
/// \since 0.1
/// \details
/// What it listens to: the track at about 11 kHz, with the drums taken
/// out first. Below 2.4 kHz, in short frames (1024 samples, 256 apart),
/// what holds still in time (a median over 17 frames) is told from what
/// holds still across frequency (a median over 17 bins); each bin keeps
/// the held share of itself, and the audio is put back together from
/// that. This harmonic part is then read a second and a half at a time, a
/// third of a second apart. In each such frame the peaks of the spectrum
/// between C2 and C7 are found, each put at its true frequency (a parabola
/// through the peak and its neighbors) and gathered into fifteenths of a
/// semitone. Every frame counts the same, loud or quiet, down to about a
/// millionth of the loudest frame (some 120 dB below it); quieter frames
/// are taken for silence. Over the track
/// that gives how much of each fifteenth there is in each of five octaves.
/// The track's tuning is where in the semitone that weight sits, on
/// average around the circle of fifteen; each note takes the five
/// fifteenths at its tuned center whole and the five on either side by
/// half.
///
/// How it decides: for each of the 24 keys the picture is turned so that
/// the key's tonic comes first, and scored with one weight per octave and
/// note for major and one set for minor. The weights are learned: fitted
/// to rekordbox's keys on the tuning halves of four private collections
/// (1,300 tracks), for the first version of the key (KeyRevision 1),
/// which read the whole audio in thirds of a semitone. On the other
/// halves, which the fit never saw, that version had rekordbox's key on
/// 68 percent of 1,245 tracks, where Mixxx's detector has it on 54 and
/// Engine DJ on 64 to 69 percent of the same tracks. This version keeps
/// those weights. Against keys set by people, on the held-back halves of
/// two public sets of electronic music (the GiantSteps key set, 302
/// clips, and the sure keys of the GiantSteps MTG key set, 575 clips), it
/// has the key on 65.2 and 64.7 percent, where the first version had it
/// on 63.9 and 57.2, rekordbox 7 on 60.6 and 59.0 and Engine DJ on 60.3
/// and 53.4 percent of the same clips.
///
/// `samples` are mono, full scale 1.0, read once and not kept. The
/// weights were fitted at 11025 Hz, which is what 44.1 kHz comes down to
/// exactly; other rates come down to between 8 and 16.5 kHz and are read
/// with the frequencies of that rate (measured: the seven tracks of the
/// test music that exist at 44.1 and at 48 kHz).
KeyAnalysis keyFromSamples(std::span<const float> samples, int sampleRateHz);

/// \brief The key of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The key is the
/// one keyFromSamples() reads from the pieces joined (which is this, fed
/// once), and what is held meanwhile is bounded, whatever the length:
/// some 1.3 MB, 1.4 MB at 8 kHz (a second and a half of audio, the drum
/// separation's last 18 short frames, and the sums). A second finish(),
/// or one of an analyzer moved from, gives AnalysisError::AlreadyFinished;
/// a feed() after finish() is ignored.
///
/// It is not thread safe: use one instance from one thread at a time (it may
/// move between threads between calls); separate instances are
/// independent.
/// \since 0.2 (named KeyAnalyser until 0.3)
class KeyAnalyzer
{
public:
    /// \brief The key analyzer for audio at `sampleRateHz`.
    /// \param sampleRateHz The rate of the audio fed, in Hz; under
    /// KeyLowestSampleRateHz, finish() reports an error.
    /// \since 0.2
    explicit KeyAnalyzer(int sampleRateHz);
    /// Destroys the analyzer.
    ~KeyAnalyzer();
    /// Moves the analyzer; the one moved from is spent.
    KeyAnalyzer(KeyAnalyzer &&) noexcept;
    /// Moves the analyzer; the one moved from is spent.
    KeyAnalyzer &operator=(KeyAnalyzer &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns.
    /// \since 0.2
    void feed(std::span<const float> samples);
    /// \brief The key of everything fed; the analyzer is spent after it.
    /// \return The key analysis; `error` says so where no sample rate was
    /// given, or it was too low, or nothing was fed, or the analyzer was
    /// spent already (AnalysisError::AlreadyFinished).
    /// \since 0.2
    KeyAnalysis finish();

private:
    class State;
    std::unique_ptr<State> m_state;
};

/// \brief What the decision is made from, for a test or a comparison to look at.
/// \param samples Mono audio, full scale 1.0; read once and not kept.
/// \param sampleRateHz The rate of `samples`, in Hz.
/// \return How much of each note there is in each of five octaves from C2
/// (entry octave * 12 + note, C first), all 60 adding up to 1; empty where
/// there is no key to be read.
/// \since 0.1
std::optional<std::array<double, 60>> pitchPicture(std::span<const float> samples, int sampleRateHz);

}  // namespace musicanalyze
