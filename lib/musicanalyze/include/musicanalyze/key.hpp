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
    /// Why there is no key, where that is not the music's doing: no
    /// samples, no sample rate, or one under KeyLowestSampleRateHz.
    std::string error;
};

/// \brief The musical key of a track, a first version.
/// \param samples Mono audio, full scale 1.0; read once and not kept. No
/// samples is an error.
/// \param sampleRateHz The rate of `samples`, in Hz; under
/// KeyLowestSampleRateHz is an error.
/// \return The key read; `error` says so where there are no samples, no
/// sample rate, or one under KeyLowestSampleRateHz. Audio too short to
/// fill one frame, or with no pitch in it, is no error: `key` is empty.
/// \since 0.1
/// \details
/// What it listens to: the track at about 11 kHz, a second and a half at a
/// time, a third of a second apart. In each such frame the peaks of the
/// spectrum between C2 and C7 are found, each put at its true frequency
/// (a parabola through the peak and its neighbors) and gathered into
/// thirds of a semitone. Every frame counts the same, loud or quiet. Over
/// the track that gives how much of each third of a semitone there is in
/// each of five octaves; the third that the track's tuning sits on is
/// taken as the center of the notes.
///
/// How it decides: for each of the 24 keys the picture is turned so that
/// the key's tonic comes first, and scored with one weight per octave and
/// note for major and one set for minor. The weights are learned: fitted
/// to rekordbox's keys on the tuning halves of four private collections
/// (1,300 tracks). On the other halves, which the fit never saw, it has
/// rekordbox's key on 68 percent of 1,245 tracks, where Mixxx's detector
/// has it on 54 and Engine DJ on 64 to 69 percent of the same tracks.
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
/// once), and what is held meanwhile is a second and a half of audio and
/// the sums.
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
    /// given, or it was too low, or nothing was fed.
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
